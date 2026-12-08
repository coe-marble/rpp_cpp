#pragma once

#include <cstdint>

#include "component_status.hpp"
#include "handover_state.hpp"

namespace rpp
{

// Bump when plugin virtual tables or exported parameter declarations change.
inline constexpr std::uint32_t cpp_plugin_abi_version = 1;

class ComponentContext;
namespace params {class Parameters;}

class Plugin {
public:
  virtual ~Plugin() = default;

  // Plugins receive the context facade; runtime and managers execute lifecycle operations.
  virtual CallbackResult on_configure(const ComponentContext &) {return {};}
  virtual CallbackResult on_cleanup() {return {};}

  CallbackResult configure(const ComponentContext & context)
  {
    return invoke_lifecycle("on_configure", [&]() {return on_configure(context);});
  }

  CallbackResult cleanup()
  {
    return invoke_lifecycle("on_cleanup", [&]() {return on_cleanup();});
  }
  virtual void reset() {}

  // Internal dispatch entry points; typed callbacks live on LifecyclePlugin.
  virtual const std::type_info & handover_state_type() const {return typeid(void);}
  virtual CallbackResult validate_handover_state(const HandoverState &) const
  {
    return CallbackResult::failure("Plugin does not implement lifecycle activation");
  }

  virtual CallbackResult activate_state(HandoverState = {})
  {
    return CallbackResult::failure("Plugin does not implement lifecycle activation");
  }

  virtual CallbackResult deactivate_state()
  {
    return CallbackResult::failure("Plugin does not implement lifecycle deactivation");
  }

  /// Validate or apply the supplied batch before the slot commits it.
  virtual CallbackResult on_override_parameters(const params::Parameters &) {return {};}

protected:
  template<typename Callback>
  static CallbackResult invoke_lifecycle(const std::string & operation, Callback && callback)
  {
    try {
      return callback();
    } catch (const std::exception & error) {
      return CallbackResult::failure(operation + " failed: " + error.what());
    } catch (...) {
      return CallbackResult::failure(operation + " failed: unknown exception");
    }
  }
};

template<typename State>
class LifecyclePlugin : public Plugin
{
public:
  const std::type_info & handover_state_type() const final {return typeid(State);}
  virtual CallbackResult on_activate(const std::optional<State> & state) = 0;
  virtual CallbackResult on_deactivate() = 0;

  CallbackResult validate_handover_state(const HandoverState & state) const final
  {
    if (state.has_value() && !state.holds<State>()) {
      return CallbackResult::failure("on_activate received an incompatible handover state");
    }
    return {};
  }

  CallbackResult activate_state(HandoverState state = {}) final
  {
    auto validation = validate_handover_state(state);
    if (!validation.success) {return validation;}
    return invoke_lifecycle("on_activate", [&]() {
               std::optional<State> owned;
               if (state.has_value()) {owned.emplace(std::move(state).template take<State>());}
               return on_activate(owned);
    });
  }

  CallbackResult deactivate_state() final
  {
    return invoke_lifecycle("on_deactivate", [&]() {return on_deactivate();});
  }
};

template<>
class LifecyclePlugin<void>: public Plugin
{
public:
  virtual CallbackResult on_activate() {return {};}
  virtual CallbackResult on_deactivate() {return {};}

  CallbackResult validate_handover_state(const HandoverState & state) const final
  {
    if (state.has_value()) {
      return CallbackResult::failure("on_activate accepts no state");
    }
    return {};
  }

  CallbackResult activate_state(HandoverState state = {}) final
  {
    auto validation = validate_handover_state(state);
    if (!validation.success) {return validation;}
    return invoke_lifecycle("on_activate", [&]() {return on_activate();});
  }

  CallbackResult deactivate_state() final
  {
    return invoke_lifecycle("on_deactivate", [&]() {return on_deactivate();});
  }
};


}  // namespace rpp
