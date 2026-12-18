#pragma once

#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>
#include <cstddef>
#include <memory>

namespace rpp
{
// Always enabled for eligible input. Keep the exported flag for existing adapters.
extern const bool RPC_BORROW_DATA;

// Heuristic sweet spot from the loopback RPC sweep: at 64 KiB, copying and
// borrowing were close to break-even. The crossover depends on the workload.
inline constexpr std::size_t RPC_MIN_BORROW_BYTES = 64 * 1024;
// Bound the number of external segments and retained owners per outgoing message.
inline constexpr std::size_t RPC_MAX_BORROWED_SEGMENTS = 64;

kj::Own<capnp::TwoPartyVatNetworkBase> make_rpc_network(
  kj::AsyncIoStream & stream, capnp::rpc::twoparty::Side side);

bool rpc_has_borrowable_input();

// Register immutable, word-aligned storage on this KJ thread before creating
// a request. The aliasing pointer must own the entire indicated byte range.
// Hold the token through adoption. Each successful loan then retains its
// own reference through write completion or cancellation.
[[nodiscard]] std::shared_ptr<const void> pin_rpc_input(
  std::shared_ptr<const void> data, std::size_t size);

capnp::Orphan<capnp::Data> borrow_rpc_data(
  capnp::AnyStruct::Reader target, capnp::Data::Reader bytes);

bool serialize_rpc_struct(capnp::AnyStruct::Reader source, capnp::AnyStruct::Builder target);

template<typename Target, typename Adopt>
bool try_write_rpc_data(Target && target, capnp::Data::Reader bytes, Adopt adopt)
{
  if (!RPC_BORROW_DATA || bytes.size() < RPC_MIN_BORROW_BYTES) {return false;}
  auto data = borrow_rpc_data(target.asReader(), bytes);
  if (data == nullptr) {return false;}
  adopt(kj::mv(data));
  return true;
}

template<typename Value, typename Init>
bool try_write_rpc_struct(const Value & value, Init init)
{
  if (!RPC_BORROW_DATA || !rpc_has_borrowable_input()) {return false;}
  using Wire = typename decltype(init())::Builds;
  typename Wire::Reader source = value;
  return serialize_rpc_struct(source, init());
}
}  // namespace rpp
