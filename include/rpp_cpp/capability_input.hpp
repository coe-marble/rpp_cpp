#pragma once

#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <capnp/capability.h>
#include <capnp/message.h>
#include <kj/async.h>
#include <kj/debug.h>

#include "rpp_cpp/component_call_executor.hpp"

namespace rpp
{

class ComponentCallExecutor;

std::shared_ptr<void> retain_capability_module(const void * address);
std::shared_ptr<void> keep_capability_module(
  std::shared_ptr<void> module, std::shared_ptr<void> capability);
std::shared_ptr<void> retain_returned_capability(
  std::shared_ptr<void> module, std::shared_ptr<void> capability, ComponentCallExecutor * executor);
capnp::Capability::Client export_capability_input(
  std::shared_ptr<void> module, kj::Own<capnp::Capability::Server> server);
kj::Promise<void> retain_capability_call(
  std::shared_ptr<void> module, kj::Promise<void> completion);

// Transport messages and plugin-owned buffers may be released as soon as the
// current call returns. All borrowed fields in this copy share its owner.
template<typename Wrapper, typename Reader>
Wrapper copy_capability_payload(Reader reader)
{
  auto message = std::make_shared<capnp::MallocMessageBuilder>();
  message->setRoot(reader);
  return Wrapper(message->getRoot<capnp::FromReader<Reader>>().asReader(), message);
}

inline std::string copy_capability_text(capnp::Text::Reader reader)
{
  return std::string(reader.begin(), reader.size());
}

// Each adapter serializes backend calls that may use a retained RPC capability.
// A detached worker owns its queue until it drains. Dropping an RPC promise
// must never join a worker that is waiting for the current transport loop.
class CapabilityCallQueue
{
public:
  CapabilityCallQueue();
  CapabilityCallQueue(const CapabilityCallQueue &) = delete;
  CapabilityCallQueue & operator=(const CapabilityCallQueue &) = delete;

  ~CapabilityCallQueue();

  template<typename Function>
  auto submit(std::shared_ptr<void> module, Function function)
  -> kj::Promise<std::invoke_result_t<Function>>
  {
    using Result = std::invoke_result_t<Function>;
    // The queue's callable is copyable even when an owned payload is move-only.
    auto work = std::make_shared<Function>(std::move(function));
    if constexpr (std::is_void_v<Result>) {
      return submit_work(std::move(module), [work] {(*work)();});
    } else {
      struct Completion
      {
        std::shared_ptr<void> module;
        std::optional<Result> result;
      };
      auto completion = std::make_shared<Completion>(Completion{module, std::nullopt});
      // The void promise publishes the stored result to the RPC loop. This also
      // avoids GCC's uninitialized-storage warnings in KJ's typed fulfiller.
      return submit_work(
        std::move(module), [work, completion] {completion->result.emplace((*work)());}
      ).then([completion] {return std::move(completion->result.value());});
    }
  }

private:
  struct State;
  kj::Promise<void> submit_work(std::shared_ptr<void> module, std::function<void()> call);
  void enqueue(std::shared_ptr<void> module, std::function<void()> call);
  std::shared_ptr<State> state_;
};

// Construct and clear this scope on the capability's transport loop. Clearing
// destroys the Cap'n Proto clients before that loop and revokes retained proxies.
class CapabilityInputScope
{
public:
  ~CapabilityInputScope() {clear();}

  template<typename Client>
  class Reference
  {
public:
    Reference(std::shared_ptr<std::optional<Client>> client)
    : client_(std::move(client)),
      executor_(kj::getCurrentThreadExecutor().addRef()),
      loop_thread_(std::this_thread::get_id())
    {}

    ~Reference() noexcept
    {
      auto release = [this] {client_->reset();};
      try {
        if (std::this_thread::get_id() == loop_thread_) {
          release();
        } else {
          executor_->executeSync(release);
        }
      } catch (const kj::Exception &) {
        // The owner clears its scope before the event loop exits.
      }
    }

    template<typename Function>
    auto call(Function function)
    {
      if (std::this_thread::get_id() == loop_thread_) {
        throw KJ_EXCEPTION(FAILED,
            "A synchronous capability call cannot run on its transport loop");
      }
      return executor_->executeSync(
        [this, &function] {
          if (!client_->has_value()) {
            throw KJ_EXCEPTION(DISCONNECTED, "Capability input has been released");
          }
          return function(client_->value());
        });
    }

    std::optional<Client> wire_client()
    {
      if (std::this_thread::get_id() == loop_thread_ && client_->has_value()) {
        return std::optional<Client>(std::in_place, client_->value());
      }
      return std::nullopt;
    }

private:
    std::shared_ptr<std::optional<Client>> client_;
    kj::Own<const kj::Executor> executor_;
    std::thread::id loop_thread_;
  };

  template<typename Client>
  std::shared_ptr<Reference<Client>> retain(Client client)
  {
    clear_expired();
    auto storage = std::make_shared<std::optional<Client>>(std::in_place, kj::mv(client));
    auto reference = std::make_shared<Reference<Client>>(storage);
    inputs_.push_back({reference, [storage] {storage->reset();}});
    return reference;
  }

  void clear()
  {
    for (auto & input : inputs_) {input.release();}
    inputs_.clear();
  }

private:
  struct Input
  {
    std::weak_ptr<void> reference;
    std::function<void()> release;
  };

  void clear_expired()
  {
    for (auto input = inputs_.begin(); input != inputs_.end(); ) {
      if (input->reference.expired()) {
        input = inputs_.erase(input);
      } else {
        ++input;
      }
    }
  }

  std::vector<Input> inputs_;
};

// Incoming references call back through the server loop. Returned references
// use the caller's existing connection and its normal blocking call boundary.
template<typename Client>
class CapabilityClient
{
public:
  using Reference = typename CapabilityInputScope::Reference<Client>;

  explicit CapabilityClient(std::shared_ptr<Reference> incoming)
  : incoming_(std::move(incoming))
  {}

  CapabilityClient(
    Client client, const kj::AsyncIoContext * io, ComponentCallExecutor * executor)
  : outgoing_(std::in_place, kj::mv(client)),
    io_(io), executor_(executor),
    loop_thread_(std::this_thread::get_id()),
    loop_(kj::getCurrentThreadExecutor().addRef())
  {}

  template<typename Function>
  auto call(Function function)
  {
    if (incoming_) {return incoming_->call(std::move(function));}
    if (std::this_thread::get_id() == loop_thread_) {
      return function(outgoing_.value()).wait(io_->waitScope);
    }
    if (executor_) {
      return executor_->call(
        [this, &function](auto & io) {return function(outgoing_.value()).wait(io.waitScope);});
    }
    return loop_->executeSync([this, &function] {return function(outgoing_.value());});
  }

  std::optional<Client> wire_client()
  {
    if (incoming_) {return incoming_->wire_client();}
    if (std::this_thread::get_id() == loop_thread_) {
      return std::optional<Client>(std::in_place, outgoing_.value());
    }
    return std::nullopt;
  }

private:
  std::shared_ptr<Reference> incoming_;
  std::optional<Client> outgoing_;
  const kj::AsyncIoContext * io_{nullptr};
  ComponentCallExecutor * executor_{nullptr};
  std::thread::id loop_thread_;
  kj::Own<const kj::Executor> loop_;
};

}  // namespace rpp
