#pragma once
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <atomic>
#include <kj/async-io.h>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "logger.hpp"
#include "runtime.hpp"
#include "rpc_control_service.hpp"
#include "capnp_server.hpp"


namespace rpp
{

template<class Threading>
class BasicRppServerHost final
{
  using SlotManager = BasicSlotManager<Threading>;
  using Timeout = typename SlotManager::Timeout;
  using SlotLoader = std::function<CallbackResult(const std::string &, const std::string &)>;

private:
  class HostedSlot
  {
public:
    HostedSlot(
      std::shared_ptr<ServerAdapter> adapter, std::shared_ptr<SlotManager> manager,
      SlotLoader loader, bool allows_dynamic_operations)
    : adapter_(std::move(adapter)),
      manager_(std::move(manager)),
      loader_(std::move(loader)),
      allows_dynamic_operations_(allows_dynamic_operations)
    {}

    std::vector<ComponentStatus> list() const
    {
      return manager_->list();
    }

    CallbackResult load(const std::string & path, const std::string & plugin)
    {
      if (!allows_dynamic_operations_) {return dynamic_operations_disabled();}
      auto result = loader_(path, plugin);
      return result.success ? refresh_adapter() : result;
    }

    CallbackResult configure(const std::string & instance_id)
    {
      const auto name = find_entry_name(instance_id);
      return name ? manager_->configure(*name, instance_id) : missing_instance(instance_id);
    }

    CallbackResult cleanup(const std::string & instance_id)
    {
      const auto name = find_entry_name(instance_id);
      return name ? manager_->cleanup(*name, instance_id) : missing_instance(instance_id);
    }

    CallbackResult activate(const std::string & instance_id, HandoverState state)
    {
      const auto name = find_entry_name(instance_id);
      return name ? manager_->activate(*name, std::move(state), instance_id) :
             missing_instance(instance_id);
    }

    CallbackResult deactivate(const std::string & instance_id)
    {
      const auto name = find_entry_name(instance_id);
      return name ? manager_->deactivate(*name, Timeout::max(), instance_id) :
             missing_instance(instance_id);
    }

    CallbackResult unload(const std::string & instance_id)
    {
      if (!allows_dynamic_operations_) {return dynamic_operations_disabled();}
      const auto name = find_entry_name(instance_id);
      if (!name) {return missing_instance(instance_id);}
      auto result = manager_->unload(*name, Timeout::max(), instance_id);
      return result.success && manager_->selected_runtime() ? refresh_adapter() : result;
    }

    CallbackResult reload(const std::string & instance_id, HandoverState state)
    {
      if (!allows_dynamic_operations_) {return dynamic_operations_disabled();}
      const auto name = find_entry_name(instance_id);
      if (!name) {return missing_instance(instance_id);}
      auto result = manager_->reload(*name, std::move(state));
      return result.success ? refresh_adapter() : result;
    }

    CallbackResult close()
    {
      return manager_->close();
    }

    CallbackResult refresh_adapter()
    {
      auto runtime = manager_->selected_runtime();
      if (!runtime) {
        return CallbackResult::failure("Hosted slot has no selected loaded component");
      }
      const auto & info = adapter_->get_info_adapter_server__();
      auto params = std::make_shared<ServerAdapterParams>();
      params->name = info.name;
      params->connection_name = info.connection_name;
      params->plugin_name = info.plugin_name;
      params->backend = runtime->template get_instance<Plugin>();
      return adapter_->configure_adapter_server__(std::move(params)) ? CallbackResult{} :
             CallbackResult::failure("Failed to bind adapter to selected hosted component");
    }

    CallbackResult override_parameters(
      const std::string & instance_id, const params::Parameters & overrides,
      params::Parameters & applied)
    {
      const auto name = find_entry_name(instance_id);
      if (!name) {return missing_instance(instance_id);}
      auto result = manager_->override_parameters(*name, overrides, Timeout::zero(), instance_id);
      if (!result.success || overrides.as_map().empty()) {return result;}

      const auto snapshot = manager_->get_parameters(*name, instance_id);
      std::map<std::string, params::ParameterValue> values;
      for (const auto & entry : overrides.as_map()) {
        values.emplace(entry.first, snapshot.as_map().at(entry.first));
      }
      applied = params::Parameters(std::move(values));
      return result;
    }

private:
    std::optional<std::string> find_entry_name(const std::string & instance_id) const
    {
      for (const auto & status : manager_->list()) {
        if (status.instance_id == instance_id) {return status.name;}
      }
      return std::nullopt;
    }

    static CallbackResult missing_instance(const std::string & instance_id)
    {
      return CallbackResult::failure("Unknown hosted component instance: " + instance_id);
    }

    static CallbackResult dynamic_operations_disabled()
    {
      return CallbackResult::failure(
        "This hosted slot is lifecycle-only; load, unload, and reload "
        "are available only for dynamic top-level components");
    }

    std::shared_ptr<ServerAdapter> adapter_;
    std::shared_ptr<SlotManager> manager_;
    SlotLoader loader_;
    bool allows_dynamic_operations_;
  };

  friend class BasicComponentRuntimeBuilder<Threading>;
  std::string host_;
  uint16_t port_;
  kj::AsyncIoContext io_;
  std::map<std::string, std::shared_ptr<ServerAdapter>> adapters_;
  std::vector<std::string> slot_order_;
  kj::Own<RpcControlService> rpc_server_impl_;
  std::unique_ptr<runtime::CapnpServer> runtime_server_;
  std::atomic<bool> shutdown_requested_;
  std::shared_ptr<RppLogger> logger_;

public:
  BasicRppServerHost(
    const std::string & host, uint16_t port,
    std::shared_ptr<RppLogger> logger = nullptr)
  : host_(host),
    port_(port),
    io_(kj::setupAsyncIo()),
    rpc_server_impl_(kj::heap<RpcControlService>(logger)),
    shutdown_requested_(false),
    logger_(logger ? std::move(logger) :
      std::make_shared<RppLogger>("rpp_server_host"))
  {
  }

  ~BasicRppServerHost()
  {
    (void)close();
  }

private:
  void add_slot(
    std::shared_ptr<ServerAdapter> adapter,
    std::shared_ptr<SlotManager> manager, SlotLoader load_component,
    bool allows_dynamic_operations)
  {
    if (!adapter || !manager || !load_component) {
      throw std::invalid_argument("Server adapter, slot manager, and loader are required");
    }
    std::string name = adapter->get_info_adapter_server__().connection_name;
    if (name.empty() || adapters_.count(name)) {
      throw std::invalid_argument("Duplicate or empty hosted slot connection name: " + name);
    }
    auto hosted_slot = std::make_shared<HostedSlot>(
      adapter, std::move(manager), std::move(load_component), allows_dynamic_operations);
    using std::placeholders::_1;
    using std::placeholders::_2;
    using std::placeholders::_3;
    rpc_server_impl_->register_slot(name, RpcControlService::SlotControl{
        adapter,
        std::bind(&HostedSlot::list, hosted_slot),
        std::bind(&HostedSlot::load, hosted_slot, _1, _2),
        std::bind(&HostedSlot::configure, hosted_slot, _1),
        std::bind(&HostedSlot::cleanup, hosted_slot, _1),
        std::bind(&HostedSlot::activate, hosted_slot, _1, _2),
        std::bind(&HostedSlot::deactivate, hosted_slot, _1),
        std::bind(&HostedSlot::unload, hosted_slot, _1),
        std::bind(&HostedSlot::reload, hosted_slot, _1, _2),
        std::bind(&HostedSlot::close, hosted_slot),
        std::bind(&HostedSlot::refresh_adapter, hosted_slot),
        allows_dynamic_operations,
        std::bind(&HostedSlot::override_parameters, hosted_slot, _1, _2, _3),
    });
    adapters_[name] = adapter;
    slot_order_.push_back(name);
    RPP_LOG_DEBUG(
      *logger_, "Registered hosted slot connection=%s.",
      name.c_str());
  }

public:
  /// Shut down every hosted slot while retaining enough state to report failures.
  CallbackResult close()
  {
    CallbackResult first_error;
    for (auto slot = slot_order_.rbegin(); slot != slot_order_.rend(); ++slot) {
      auto result = rpc_server_impl_->close_slot(*slot);
      if (!result.success && first_error.success) {first_error = std::move(result);}
    }
    return first_error;
  }

  kj::AsyncIoContext & get_io_context() {return io_;}
  const kj::AsyncIoContext & get_io_context() const {return io_;}

  void run()
  {
    RPP_LOG_INFO(
      *logger_, "Starting runtime host host=%s port=%d adapters=%zu.",
      host_.c_str(), port_, adapters_.size());
    shutdown_requested_.store(false);
    rpc_server_impl_->set_adapters(adapters_);
    rpc_server_impl_->set_on_shutdown_callback(
      [this]() {
        this->shutdown();
      });

    kj::Own<runtime::PluginRuntime::Server> owned_server(
      static_cast<runtime::PluginRuntime::Server *>(rpc_server_impl_.get()),
      kj::NullDisposer::instance
    );

    auto runtime_server_cap = capnp::Capability::Client(std::move(owned_server));
    runtime_server_ = std::make_unique<runtime::CapnpServer>(
      io_, host_, port_, runtime_server_cap, adapters_
    );
    RPP_LOG_INFO(
      *logger_, "Runtime host listening host=%s port=%d.",
      host_.c_str(), port_);

    kj::Timer & timer = io_.provider->getTimer();
    std::function<kj::Promise<void>()> checkShutdown;
    checkShutdown = [&]() -> kj::Promise<void> {
        if (shutdown_requested_.load()) {
          return kj::READY_NOW;
        }
        return timer.afterDelay(10 * kj::MILLISECONDS)
               .then(checkShutdown);
      };
    checkShutdown().wait(io_.waitScope);
    RPP_LOG_INFO(*logger_, "Stopping runtime host.");

    for (auto & [name, adapter] : adapters_) {
      RPP_LOG_DEBUG(
        *logger_, "Stopping runtime adapter connection=%s.",
        name.c_str());
      adapter->close_adapter_server__();
    }

    RPP_LOG_INFO(*logger_, "Runtime host stopped.");

  }

  void shutdown()
  {
    shutdown_requested_.store(true);
  }
};

} // namespace rpp
