#include "rpp_cpp/rpc_data.hpp"

#include <capnp/serialize-async.h>
#include <kj/debug.h>
#include <kj/list.h>
#include <kj/refcount.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace rpp
{
const bool RPC_BORROW_DATA = true;

namespace
{
using Network = capnp::TwoPartyVatNetworkBase;
using Side = capnp::rpc::twoparty::Side;
using VatId = capnp::rpc::twoparty::VatId;
using Segment = kj::ArrayPtr<const capnp::word>;
// RPC dispatch and serialization run on the same KJ event loop. Only bytes
// inside a live, immutable receive segment on this thread are eligible.
bool contains(Segment segment, const void * address, size_t size)
{
  const auto offset = reinterpret_cast<uintptr_t>(address) -
    reinterpret_cast<uintptr_t>(segment.begin());
  const auto bytes = segment.size() * sizeof(capnp::word);
  return offset < bytes && size <= bytes - offset;
}

struct Storage
{
  kj::Own<capnp::MessageReader> reader;
  std::shared_ptr<const void> external;
  std::vector<Segment> segments;
};

// Readers may be released on a different thread. Only register large
// inputs, and discard expired entries on the event loop that created them.
thread_local std::vector<std::weak_ptr<Storage>> inputs;

class Incoming final : public capnp::IncomingRpcMessage, private capnp::MessageReader
{
public:
  explicit Incoming(kj::Own<capnp::MessageReader> input)
  : MessageReader(input->getOptions()), reader(kj::mv(input))
  {
    // A Data field cannot span segments. Allocate shared ownership only
    // for segments large enough to hold a borrowable field.
    for (unsigned id = 0; ; ++id) {
      auto segment = reader->getSegment(id);
      if (segment.begin() == nullptr) {break;}
      words += segment.size();
      if (id < inline_segments.size()) {
        inline_segments[id] = segment;
      } else {
        remaining.push_back(segment);
      }
      if (segment.size() * sizeof(capnp::word) >= RPC_MIN_BORROW_BYTES) {
        if (!storage) {storage = std::make_shared<Storage>();}
        storage->segments.push_back(segment);
      }
    }
    if (storage) {
      storage->reader = kj::mv(reader);
      inputs.erase(std::remove_if(inputs.begin(), inputs.end(),
        [](const auto & item) {return item.expired();}), inputs.end());
      inputs.emplace_back(storage);
    }
  }

  capnp::AnyPointer::Reader getBody() override {return getRoot<capnp::AnyPointer>();}
  size_t sizeInWords() override {return words;}

private:
  Segment getSegment(unsigned id) override
  {
    if (id < inline_segments.size()) {return inline_segments[id];}
    const auto index = id - inline_segments.size();
    if (index >= remaining.size()) {return nullptr;}
    return remaining[index];
  }

  kj::Own<capnp::MessageReader> reader;
  std::shared_ptr<Storage> storage;
  // The RPC envelope and payload commonly occupy one segment each.
  std::array<Segment, 2> inline_segments{};
  std::vector<Segment> remaining;
  size_t words = 0;
};

// Outgoing builders stay on the KJ thread. Keep them inline, and only
// index an unsent builder when there is a possible source for a loan.
struct Frame
{
  explicit Frame(unsigned hint)
  : message(hint ? hint : capnp::SUGGESTED_FIRST_SEGMENT_WORDS) {}
  kj::ListLink<Frame> link;
  // Reverse destruction order keeps the external segments alive through teardown.
  std::vector<std::shared_ptr<Storage>> owners;
  capnp::MallocMessageBuilder message;
};

thread_local kj::List<Frame, &Frame::link> outputs;

class Outgoing final : public capnp::OutgoingRpcMessage, public kj::Refcounted
{
public:
  Outgoing(unsigned hint, kj::AsyncIoStream & stream, kj::Promise<void> & writes)
  : frame(hint), stream(stream), writes(writes)
  {
    if (rpc_has_borrowable_input()) {outputs.add(frame);}
  }

  ~Outgoing() noexcept(false) override
  {
    if (frame.link.isLinked()) {outputs.remove(frame);}
  }

  capnp::AnyPointer::Builder getBody() override
  {
    return frame.message.getRoot<capnp::AnyPointer>();
  }

  size_t sizeInWords() override {return frame.message.sizeInWords();}

  void send() override
  {
    if (frame.link.isLinked()) {outputs.remove(frame);}
    writes = writes.then([output = &stream, pending = kj::addRef(*this)]() mutable {
          auto write = capnp::writeMessage(*output, pending->frame.message);
          return write.attach(kj::mv(pending));
      }).eagerlyEvaluate([output = &stream](kj::Exception && error) -> kj::Promise<void> {
          output->abortRead();
          return kj::mv(error);
        });
  }

private:
  Frame frame;
  kj::AsyncIoStream & stream;
  kj::Promise<void> & writes;
};

// Standard two-party framing. Keeping explicit ownership of each outgoing
// builder lets us pin received data even after the RPC context is released.
class BorrowingNetwork final : public Network, private Network::Connection
{
public:
  BorrowingNetwork(kj::AsyncIoStream & stream, Side side)
  : stream(stream), side(side)
  {
    peer.initRoot<VatId>().setSide(side == Side::CLIENT ? Side::SERVER : Side::CLIENT);
  }

  kj::Maybe<kj::Own<Network::Connection>> connect(VatId::Reader id) override
  {
    if (id.getSide() == side) {return nullptr;}
    return connection();
  }

  kj::Promise<kj::Own<Network::Connection>> accept() override
  {
    if (side == Side::CLIENT || accepted) {return kj::NEVER_DONE;}
    accepted = true;
    return connection();
  }

private:
  kj::Own<Network::Connection> connection()
  {
    return kj::Own<Network::Connection>(this, kj::NullDisposer::instance);
  }

  VatId::Reader getPeerVatId() override {return peer.getRoot<VatId>();}

  kj::Own<capnp::OutgoingRpcMessage> newOutgoingMessage(unsigned hint) override
  {
    return kj::refcounted<Outgoing>(hint, stream, writes);
  }

  using Input = kj::Maybe<kj::Own<capnp::IncomingRpcMessage>>;
  kj::Promise<Input> receiveIncomingMessage() override
  {
    auto wrap_message = [](auto reader) -> Input {
        KJ_IF_MAYBE(message, reader) {
          kj::Own<capnp::IncomingRpcMessage> incoming = kj::heap<Incoming>(kj::mv(*message));
          return kj::mv(incoming);
        }
        return nullptr;
      };
    return capnp::tryReadMessage(stream).then(kj::mv(wrap_message));
  }

  kj::Promise<void> shutdown() override
  {
    return writes.then([this] {stream.shutdownWrite();});
  }

  kj::AsyncIoStream & stream;
  Side side;
  bool accepted = false;
  capnp::MallocMessageBuilder peer;
  kj::Promise<void> writes = kj::READY_NOW;
};

Frame * find_frame(capnp::AnyStruct::Reader target)
{
  for (auto & frame : outputs) {
    for (auto segment : frame.message.getSegmentsForOutput()) {
      if (contains(segment, target.getDataSection().begin(), 1)) {return &frame;}
    }
  }
  return nullptr;
}

capnp::Orphan<capnp::Data> borrow(Frame & frame, capnp::Data::Reader bytes)
{
  if (bytes.size() < RPC_MIN_BORROW_BYTES || frame.owners.size() >= RPC_MAX_BORROWED_SEGMENTS) {
    return {};
  }
  // External segments must be word-aligned and must not expose trailing padding.
  if (bytes.size() % sizeof(capnp::word) != 0 ||
    reinterpret_cast<uintptr_t>(bytes.begin()) % alignof(capnp::word) != 0)
  {
    return {};
  }
  for (auto & input : inputs) {
    auto owner = input.lock();
    if (!owner) {continue;}
    for (auto segment : owner->segments) {
      if (contains(segment, bytes.begin(), bytes.size())) {
        frame.owners.push_back(std::move(owner));
        return frame.message.getOrphanage().referenceExternalData(bytes);
      }
    }
  }
  return {};
}

void copy_fields(capnp::AnyStruct::Reader source, capnp::AnyStruct::Builder target, Frame & frame)
{
  auto data = source.getDataSection();
  std::copy(data.begin(), data.end(), target.getDataSection().begin());
  auto pointers = source.getPointerSection();
  auto results = target.getPointerSection();
  for (unsigned i = 0; i < pointers.size(); ++i) {
    auto field = pointers[i];
    if (field.isStruct()) {
      auto child = field.getAs<capnp::AnyStruct>();
      auto dest = results[i].initAsAnyStruct(
        child.getDataSection().size() / sizeof(capnp::word), child.getPointerSection().size());
      copy_fields(child, dest, frame);
      continue;
    }
    if (field.isList()) {
      // Fetch the list once. Following the same pointer twice also charges
      // the entire payload twice against Cap'n Proto's traversal limit.
      auto list = field.getAs<capnp::AnyList>();
      if (list.getElementSize() == capnp::ElementSize::BYTE) {
        auto payload = borrow(frame, {list.getRawBytes().begin(), list.size()});
        if (payload != nullptr) {
          results[i].adopt(kj::mv(payload));
          continue;
        }
      }
      results[i].setAs<capnp::AnyList>(list);
      continue;
    }
    results[i].set(field);
  }
}
}  // namespace

std::shared_ptr<const void> pin_rpc_input(std::shared_ptr<const void> data, std::size_t size)
{
  if (!RPC_BORROW_DATA || !data || size < RPC_MIN_BORROW_BYTES ||
    size % sizeof(capnp::word) != 0 ||
    reinterpret_cast<uintptr_t>(data.get()) % alignof(capnp::word) != 0)
  {
    return {};
  }
  auto storage = std::make_shared<Storage>();
  storage->segments.emplace_back(
    static_cast<const capnp::word *>(data.get()), size / sizeof(capnp::word));
  storage->external = std::move(data);
  inputs.erase(std::remove_if(inputs.begin(), inputs.end(),
    [](const auto & item) {return item.expired();}), inputs.end());
  inputs.emplace_back(storage);
  return storage;
}

bool rpc_has_borrowable_input()
{
  while (!inputs.empty() && inputs.back().expired()) {inputs.pop_back();}
  return !inputs.empty();
}

kj::Own<capnp::TwoPartyVatNetworkBase> make_rpc_network(kj::AsyncIoStream & stream, Side side)
{
  if (RPC_BORROW_DATA) {return kj::heap<BorrowingNetwork>(stream, side);}
  return kj::heap<capnp::TwoPartyVatNetwork>(stream, side);
}

capnp::Orphan<capnp::Data> borrow_rpc_data(
  capnp::AnyStruct::Reader target, capnp::Data::Reader bytes)
{
  auto frame = find_frame(target);
  if (!frame) {return {};}
  return borrow(*frame, bytes);
}

bool serialize_rpc_struct(capnp::AnyStruct::Reader source, capnp::AnyStruct::Builder target)
{
  // Preserve fields from a newer schema by falling back to the original setter.
  if (source.getDataSection().size() > target.getDataSection().size() ||
    source.getPointerSection().size() > target.getPointerSection().size()) {return false;}
  auto frame = find_frame(target.asReader());
  if (!frame) {return false;}
  copy_fields(source, target, *frame);
  return true;
}
}  // namespace rpp
