#pragma once
#include <utility>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "adapter_bases.hpp"
#include "component_call_executor.hpp"
#include "child_process.hpp"
#include "data_model.hpp"
#include "network_utils.hpp"
#include "plugin_loader.hpp"
#include "rpc_control_service.hpp"
#include "logger.hpp"
#include "parameter_json.hpp"

namespace rpp
{

using ClientAdapterOwner = std::shared_ptr<ClientAdapter>;

struct ExternalComponentSpec
{
  std::string component_path;
  PluginInfo plugin_info;
  std::string connection_name;
  std::string slot_declaration;
  params::Parameters parameter_context;
};

class ExternalComponentProcessRegistry final
{
public:
  ExternalComponentProcessRegistry()
  {
    register_server("python", "rpp_component_server_python");
    register_server("cpp", "rpp_component_server_cpp");
  }

  void register_server(const std::string & language, const std::string & command)
  {
    if (language.empty() || command.empty()) {
      throw std::invalid_argument(
              "External component server language and command are required.");
    }
    commands_[to_lower_copy(language)] = command;
  }

  const std::string & command_for(const std::string & language) const
  {
    auto server = commands_.find(to_lower_copy(language));
    if (server == commands_.end()) {
      throw std::runtime_error(
              "No external component server is registered for source language '" +
              language + "'.");
    }
    return server->second;
  }

private:
  std::map<std::string, std::string> commands_;
};

class ExternalComponentProcess final
{
public:
  /// Lifecycle-owner only. All components in a shared host observe the same exit.
  std::optional<int> exit_status(
    std::chrono::milliseconds timeout = std::chrono::milliseconds::zero())
  {
    return process_.try_wait(timeout);
  }

  CallbackResult override_parameters(
    const std::string & connection_name, const params::Parameters & overrides,
    params::Parameters & applied)
  {
    return executor_.call([&](kj::AsyncIoContext &) {
               return rpc_client_->override_parameters(connection_name, overrides, &applied);
      });
  }

  CallbackResult configure_component(const std::string & name)
  {
    return executor_.call(
      [this, &name](kj::AsyncIoContext &) {
        return rpc_client_->configure_component(name);
      });
  }

  CallbackResult cleanup_component(const std::string & name)
  {
    if (const auto status = exit_status()) {return host_lost(*status);}
    return executor_.call(
      [this, &name](kj::AsyncIoContext &) {
        return rpc_client_->cleanup_component(name);
      });
  }

  CallbackResult activate_component(
    const std::string & name, const ClientAdapter & adapter, HandoverState state)
  {
    return executor_.call(
      [this, &name, &adapter, state = std::move(state)](kj::AsyncIoContext &) mutable {
        return rpc_client_->activate_component(name, adapter, std::move(state));
      });
  }

  CallbackResult deactivate_component(const std::string & name)
  {
    if (const auto status = exit_status()) {return host_lost(*status);}
    return executor_.call(
      [this, &name](kj::AsyncIoContext &) {
        return rpc_client_->deactivate_component(name);
      });
  }

  CallbackResult load_component(
    const std::string & component_path, const std::string & plugin_name,
    const std::string & connection_name)
  {
    return executor_.call(
      [this, &component_path, &plugin_name, &connection_name](kj::AsyncIoContext &) {
        return rpc_client_->load_component(component_path, plugin_name, connection_name);
      });
  }

  CallbackResult unload_component(const std::string & instance_id)
  {
    return executor_.call(
      [this, &instance_id](kj::AsyncIoContext &) {
        return rpc_client_->unload_component(instance_id);
      });
  }

  CallbackResult reload_component(
    const std::string & instance_id,
    capnp::List<runtime::HandoverState>::Reader handover_states = {})
  {
    return executor_.call(
      [this, &instance_id, handover_states](kj::AsyncIoContext &) {
        return rpc_client_->reload_component(instance_id, handover_states);
      });
  }

  struct PreparedComponents
  {
    std::shared_ptr<ExternalComponentProcess> process;
    std::vector<std::shared_ptr<Plugin>> instances;
  };

  static PreparedComponents create(
    const std::string & language,
    const std::string & rpp_home,
    const std::vector<ExternalComponentSpec> & components,
    const ExternalComponentProcessRegistry & process_registry,
    const std::string & host = "127.0.0.1",
    std::shared_ptr<RppLogger> logger = nullptr, bool allow_dynamic_components = false)
  {
    if (components.empty()) {
      throw std::invalid_argument(
              "External component runtime requires a component.");
    }

    const auto port = get_available_port();
    const auto & server_command = process_registry.command_for(language);
    if (!logger) {
      logger = std::make_shared<RppLogger>(
        LoggerOptions{
          LogLevel::DEBUG, "rpp_external_runtime"});
    }
    std::vector<ClientAdapterOwner> adapter_owners;
    std::vector<std::shared_ptr<Plugin>> instances;
    std::vector<std::string> command{
      server_command, "--host", host,
      "--port", std::to_string(port), "--home", rpp_home,
    };
    if (allow_dynamic_components) {command.push_back("--allow-dynamic-components");}
    const auto serialized_context =
      params::parameters_to_json(components.front().parameter_context);
    if (!serialized_context.empty()) {
      command.insert(command.end(), {"--parameter-context", serialized_context.dump()});
    }
    for (const auto & component : components) {
      if (params::parameters_to_json(component.parameter_context) != serialized_context) {
        throw std::invalid_argument("Components in one host must use the same script parameters");
      }
      auto adapter = load_plugin_adapter_client(
        component.plugin_info,
        component.plugin_info.plugin_name + "_client",
        component.connection_name,
        "create_plugin_client",
        logger);
      auto plugin = dynamic_cast<Plugin *>(adapter.get());
      if (plugin == nullptr) {
        throw std::runtime_error(
                "Adapted component client does not implement Plugin.");
      }
      std::shared_ptr<ClientAdapter> adapter_owner = std::move(adapter);
      adapter_owners.push_back(adapter_owner);
      instances.emplace_back(adapter_owner, plugin);
      command.insert(
        command.end(), {
          "--path", component.component_path,
          "--plugin", component.plugin_info.plugin_name,
          "--conn", component.connection_name,
        });
      // Python hosts implement the shared control protocol but do not yet
      // construct remotely managed slots. The C++ component server receives
      // the declaration needed to construct a native-equivalent host slot.
      if (to_lower_copy(language) == "cpp") {
        command.insert(command.end(), {"--slot", component.slot_declaration});
      }
    }

    return {
      std::make_shared<ExternalComponentProcess>(
        std::move(command), host, port, std::move(adapter_owners),
        std::chrono::seconds(5), std::move(logger)),
      std::move(instances),
    };
  }

  ExternalComponentProcess(
    std::vector<std::string> command,
    const std::string & host,
    uint16_t port,
    std::vector<ClientAdapterOwner> adapter_clients,
    std::chrono::milliseconds startup_timeout = std::chrono::seconds(5),
    std::shared_ptr<RppLogger> logger = nullptr)
  : process_(std::move(command)),
    rpc_client_context_(nullptr),
    adapter_clients_(std::move(adapter_clients)),
    logger_(logger ? std::move(logger) : std::make_shared<RppLogger>(
        LoggerOptions{LogLevel::DEBUG, "rpp_external_runtime"}))
  {
    if (adapter_clients_.empty()) {
      throw std::invalid_argument(
              "External component runtime requires an adapter client.");
    }
    process_.start();
    executor_.start();
    executor_started_ = true;
    RPP_LOG_DEBUG(*logger_, "Child process started; waiting for runtime.");
    try {
      executor_.call(
        [this, &host, port, startup_timeout](kj::AsyncIoContext & io) {
          RPP_LOG_DEBUG(
            *logger_, "Connecting to runtime host=%s port=%d.",
            host.c_str(), port);
          rpc_client_context_ = std::make_unique<RppRuntimeClientContext>(
            host, port, startup_timeout, &io);
          for (const auto & adapter_client : adapter_clients_) {
            if (!adapter_client->connect_adapter_client__(
              *rpc_client_context_, std::ref(executor_)))
            {
              throw std::runtime_error(
                "Failed to connect external component adapter client.");
            }
          }
          rpc_client_ = std::make_unique<RpcControlClient>(
            *rpc_client_context_, logger_);
          RPP_LOG_DEBUG(*logger_, "Runtime connection established.");
        });
    } catch (const kj::Exception & error) {
      RPP_LOG_ERROR(
        *logger_, "Runtime connection failed: %s.",
        error.getDescription().cStr());
      throw std::runtime_error(
              "Timed out connecting to external component server.");
    }
  }

  ~ExternalComponentProcess()
  {
    close();
  }

  CallbackResult close()
  {
    CallbackResult result;
    if (executor_started_) {
      try {
        executor_.call(
          [this](kj::AsyncIoContext &) {
            // Destroy the capabilities before their KJ context, on its own
            // thread, even when the shutdown RPC fails during disconnection.
            auto context = std::move(rpc_client_context_);
            auto client = std::move(rpc_client_);
            adapter_clients_.clear();
            if (client && !exit_status()) {client->shutdown();}
          });
      } catch (const std::exception & error) {
        result = CallbackResult::failure(error.what());
      } catch (...) {
        result = CallbackResult::failure("Unknown runtime disconnection failure");
      }
      executor_.stop();
      executor_started_ = false;
    }
    try {
      process_.wait(std::chrono::seconds(2));
    } catch (const std::exception &) {
      try {
        process_.terminate();
        try {
          process_.wait(std::chrono::seconds(2));
        } catch (const std::exception &) {
          process_.kill();
          process_.wait(std::chrono::seconds(2));
        }
      } catch (const std::exception & error) {
        if (result.success) {result = CallbackResult::failure(error.what());}
      }
    }
    return result;
  }

  ExternalComponentProcess(const ExternalComponentProcess &) = delete;
  ExternalComponentProcess & operator=(const ExternalComponentProcess &) = delete;

private:
  static CallbackResult host_lost(int status)
  {
    return CallbackResult::failure(
      "External component host exited with status " + std::to_string(status));
  }

  ChildProcess process_;
  ComponentCallExecutor executor_;
  bool executor_started_ = false;
  std::unique_ptr<RppRuntimeClientContext> rpc_client_context_;
  std::vector<ClientAdapterOwner> adapter_clients_;
  std::shared_ptr<RppLogger> logger_;
  std::unique_ptr<RpcControlClient> rpc_client_;
};

}  // namespace rpp
