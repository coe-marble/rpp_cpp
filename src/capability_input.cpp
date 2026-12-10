#include "rpp_cpp/capability_input.hpp"
#include "rpp_cpp/component_call_executor.hpp"

#include <dlfcn.h>

#include <condition_variable>
#include <deque>
#include <mutex>

namespace rpp
{

std::shared_ptr<void> retain_capability_module(const void * address)
{
  Dl_info info{};
  if (dladdr(address, &info) == 0) {return {};}
  auto * module = dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD);
  if (!module) {return {};}  // Statically linked adapter code lives in the executable.
  return std::shared_ptr<void>(module, [](void * handle) {dlclose(handle);});
}

std::shared_ptr<void> keep_capability_module(
  std::shared_ptr<void> module, std::shared_ptr<void> capability)
{
  struct Owner
  {
    std::shared_ptr<void> module;
    std::shared_ptr<void> capability;
  };
  auto * address = capability.get();
  return std::shared_ptr<void>(
    std::make_shared<Owner>(Owner{std::move(module), std::move(capability)}), address);
}

capnp::Capability::Client export_capability_input(
  std::shared_ptr<void> module, kj::Own<capnp::Capability::Server> server)
{
  return capnp::Capability::Client(server.attach(std::move(module)));
}

std::shared_ptr<void> retain_returned_capability(
  std::shared_ptr<void> module, std::shared_ptr<void> capability, ComponentCallExecutor * executor)
{
  auto owned_capability = keep_capability_module(std::move(module), std::move(capability));
  if (!executor) {return owned_capability;}
  auto * address = owned_capability.get();
  return std::shared_ptr<void>(executor->retain(std::move(owned_capability)), address);
}

kj::Promise<void> retain_capability_call(
  std::shared_ptr<void> module, kj::Promise<void> completion)
{
  return completion.attach(std::move(module));
}

struct CapabilityCallQueue::State
{
  struct Work
  {
    // The callable's destructor also executes generated adapter code.
    std::shared_ptr<void> module;
    std::function<void()> call;
  };

  void drain()
  {
    for (;; ) {
      Work work;
      {
        std::unique_lock<std::mutex> lock(mutex);
        ready.wait(lock, [this] {return stopping || !calls.empty();});
        if (calls.empty()) {return;}
        work = std::move(calls.front());
        calls.pop_front();
      }
      work.call();
    }
  }

  std::mutex mutex;
  std::condition_variable ready;
  std::deque<Work> calls;
  bool running{false};
  bool stopping{false};
};

CapabilityCallQueue::CapabilityCallQueue()
: state_(std::make_shared<State>())
{}

CapabilityCallQueue::~CapabilityCallQueue()
{
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->stopping = true;
  }
  state_->ready.notify_one();
}

kj::Promise<void> CapabilityCallQueue::submit_work(
  std::shared_ptr<void> module, std::function<void()> call)
{
  auto completion = kj::newPromiseAndCrossThreadFulfiller<void>();
  auto fulfiller = std::make_shared<decltype(completion.fulfiller)>(kj::mv(completion.fulfiller));
  enqueue(
    std::move(module), [call = std::move(call), fulfiller] {
      if (!(*fulfiller)->isWaiting()) {return;}
      try {
        call();
        (*fulfiller)->fulfill();
      } catch (const kj::Exception & error) {
        (*fulfiller)->reject(kj::Exception(error));
      } catch (const std::exception & error) {
        (*fulfiller)->reject(KJ_EXCEPTION(FAILED, error.what()));
      } catch (...) {
        (*fulfiller)->reject(KJ_EXCEPTION(FAILED, "Capability backend call failed"));
      }
    });
  return kj::mv(completion.promise);
}

void CapabilityCallQueue::enqueue(std::shared_ptr<void> module, std::function<void()> call)
{
  auto state = state_;
  std::lock_guard<std::mutex> lock(state->mutex);
  state->calls.push_back({std::move(module), std::move(call)});
  if (!state->running) {
    try {
      std::thread([state] {state->drain();}).detach();
      state->running = true;
    } catch (...) {
      state->calls.pop_back();
      throw;
    }
  }
  state->ready.notify_one();
}

}  // namespace rpp
