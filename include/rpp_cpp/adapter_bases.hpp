#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <kj/async-io.h>
#include <capnp/any.h>
#include "adapter_info.hpp"
#include "rpc_data.hpp"
#include "handover_state.hpp"
#include <capnp/rpc-twoparty.h>


namespace rpp
{

class ComponentCallExecutor;

// Consume transport rejections on the KJ thread before waiting for a value.
// A disconnected peer has no Response to unwrap. Send an owned error through
// the executor so the caller's slot guard can report a failed invocation.
template<class Results>
capnp::Response<Results> wait_for_rpc_response(
  capnp::RemotePromise<Results> pending, kj::WaitScope & wait_scope)
{
  std::optional<capnp::Response<Results>> response;
  std::optional<kj::Exception> failure;
  pending.then(
    [&](capnp::Response<Results> && value) {response.emplace(std::move(value));},
    [&](kj::Exception && error) {failure.emplace(std::move(error));}).wait(wait_scope);
  if (failure) {
    if (failure->getType() == kj::Exception::Type::DISCONNECTED) {
      throw std::runtime_error(
              std::string("RPC peer disconnected: ") + failure->getDescription().cStr());
    }
    // Preserve KJ's error type for application failures. A custom exception
    // callback may return, but we still cannot manufacture a valid response.
    kj::throwRecoverableException(std::move(*failure));
    throw std::runtime_error("RPC completed without a response");
  }
  return std::move(response.value());
}

class RppRuntimeClientContext {

  using VatId = capnp::rpc::twoparty::VatId;

public:
  RppRuntimeClientContext(
    const std::string & host, uint16_t port,
    std::chrono::milliseconds timeout = std::chrono::seconds(5),
    kj::AsyncIoContext * io = nullptr)
  : host_(host), port_(port),
    owned_io_(io == nullptr ?
      std::make_unique<kj::AsyncIoContext>(kj::setupAsyncIo()) :
      nullptr),
    io_(io != nullptr ? io : owned_io_.get())
  {
    auto & network = io_->provider->getNetwork();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
      try {
        auto address = network.parseAddress(host_, port_).wait(io_->waitScope);
        stream_ = address->connect().wait(io_->waitScope);
        break;
      } catch (const kj::Exception &) {
        if (std::chrono::steady_clock::now() >= deadline) {
          throw;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }

    vat_network_ = make_rpc_network(
                *stream_, capnp::rpc::twoparty::Side::CLIENT);

    client_ = kj::heap<capnp::RpcSystem<VatId>>(*vat_network_, nullptr);
  }

  capnp::Capability::Client get_client() const
  {
    VatId::Reader vat_id_msg;
    return client_->bootstrap(vat_id_msg);
  }

  const std::string & get_host() const {return host_;}
  uint16_t get_port() const {return port_;}
  const kj::AsyncIoContext & get_io_context() const {return *io_;}

private:
  std::string host_;
  uint16_t port_;
  std::unique_ptr<kj::AsyncIoContext> owned_io_;
  kj::AsyncIoContext * io_;
  kj::Own<kj::AsyncIoStream> stream_;
  kj::Own<capnp::TwoPartyVatNetworkBase> vat_network_;
  mutable kj::Own<capnp::RpcSystem<capnp::rpc::twoparty::VatId>> client_;
};


class ServerAdapter {
public:
  virtual ~ServerAdapter() = default;
  virtual bool configure_adapter_server__(
    std::shared_ptr<ServerAdapterParams> info) = 0;
  virtual void start_adapter_server__(
    kj::AsyncIoContext & io, std::string host, uint16_t port) = 0;
  virtual capnp::Capability::Client create_capability_adapter_server__() = 0;
  virtual void close_adapter_server__() = 0;
  virtual const ServerAdapterInfo & get_info_adapter_server__() const = 0;
  virtual CallbackResult decode_lifecycle_state__(
    uint64_t schema_id, capnp::AnyPointer::Reader payload, HandoverState & state) const
  {
    if (schema_id != 0 || !payload.isNull()) {
      return CallbackResult::failure("Adapter does not support lifecycle state");
    }
    state = HandoverState{};
    return {};
  }
  virtual CallbackResult encode_lifecycle_state__(
    const HandoverState & state, uint64_t & schema_id, capnp::AnyPointer::Builder payload) const
  {
    if (state.has_value()) {
      return CallbackResult::failure("Adapter does not support lifecycle state");
    }
    schema_id = 0;
    (void)payload;
    return {};
  }

};

class ClientAdapter {
public:
  virtual ~ClientAdapter() = default;
  virtual bool configure_adapter_client__(std::shared_ptr<ClientAdapterParams> info) = 0;
  virtual bool connect_adapter_client__(
    const RppRuntimeClientContext & context,
    std::optional<std::reference_wrapper<ComponentCallExecutor>> executor =
    std::nullopt) = 0;
  virtual const ClientAdapterInfo & get_info_adapter_client__() const = 0;
  virtual CallbackResult decode_lifecycle_state__(
    uint64_t schema_id, capnp::AnyPointer::Reader payload, HandoverState & state) const
  {
    if (schema_id != 0 || !payload.isNull()) {
      return CallbackResult::failure("Adapter does not support lifecycle state");
    }
    state = HandoverState{};
    return {};
  }
  virtual CallbackResult encode_lifecycle_state__(
    const HandoverState & state, uint64_t & schema_id, capnp::AnyPointer::Builder payload) const
  {
    if (state.has_value()) {
      return CallbackResult::failure("Adapter does not support lifecycle state");
    }
    schema_id = 0;
    (void)payload;
    return {};
  }
};


}  // namespace rpp
