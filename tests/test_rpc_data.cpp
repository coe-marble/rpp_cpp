#include <gtest/gtest.h>
#include <rpp_cpp/rpc_data.hpp>
#include <capnp_gen/test_capability/capability.capnp.h>
#include <algorithm>
#include <array>

namespace
{
using Reader = schema::test_capability::ValueReader;
using Side = capnp::rpc::twoparty::Side;
using VatId = capnp::rpc::twoparty::VatId;

class Echo final : public Reader::Server
{
  kj::Promise<void> readSample(ReadSampleContext context) override
  {
    auto input = context.getParams().getSample();
    auto results = context.getResults();
    bool initialized = false;
    const bool serialized = rpp::try_write_rpc_struct(input, [&] {
          initialized = true;
          return results.initSample();
        });
    if (!serialized) {
      results.setSample(input);
    }
    if (!rpp::try_write_rpc_data(results, input.getCells(), [&](auto bytes) {
        results.adoptCells(kj::mv(bytes));
        }))
    {
      results.setCells(input.getCells());
    }
    auto original = input.getCells();
    if (original.size() <= rpp::RPC_MIN_BORROW_BYTES / 2) {
      EXPECT_FALSE(initialized);
      EXPECT_FALSE(serialized);
    }
    auto output = results.asReader().getSample().getCells();
    const bool expected = original.size() >= rpp::RPC_MIN_BORROW_BYTES &&
      original.size() % sizeof(capnp::word) == 0;
    EXPECT_EQ(original.begin() == output.begin(), expected);
    EXPECT_EQ(original.begin() == results.asReader().getCells().begin(), expected);
    context.releaseParams();
    return kj::READY_NOW;
  }
};

TEST(RpcData, ExternalInputSurvivesItsCallerAndReleasesOnCancellation)
{
  auto io = kj::setupAsyncIo();
  auto pipe = io.provider->newTwoWayPipe();
  constexpr auto size = rpp::RPC_MIN_BORROW_BYTES;
  auto storage = std::make_shared<std::array<kj::byte, size + 8>>();
  std::weak_ptr<void> lifetime = storage;
  auto ptr = storage->data();
  EXPECT_FALSE(rpp::pin_rpc_input({storage, ptr + 1}, size));
  EXPECT_FALSE(rpp::pin_rpc_input({storage, ptr}, size - 8));
  EXPECT_FALSE(rpp::pin_rpc_input({storage, ptr}, size + 1));
  {
    auto network = rpp::make_rpc_network(*pipe.ends[1], Side::CLIENT);
    capnp::RpcSystem<VatId> client(*network, nullptr);
    auto endpoint = client.bootstrap(VatId::Reader()).castAs<Reader>();
    auto token = rpp::pin_rpc_input({storage, ptr}, size);
    ASSERT_TRUE(token);
    auto request = endpoint.readSampleRequest();
    ASSERT_TRUE(rpp::try_write_rpc_data(request, {ptr, size}, [&](auto bytes) {
        request.adoptCells(kj::mv(bytes));
        }));
    EXPECT_EQ(request.asReader().getCells().begin(), ptr);
    token.reset();
    storage.reset();
    auto pending = request.send();
    // The other end never reads. Cancellation must drop the pending frame.
    EXPECT_FALSE(lifetime.expired());
  }
  EXPECT_TRUE(lifetime.expired());
  EXPECT_FALSE(rpp::rpc_has_borrowable_input());
}

TEST(RpcData, ClientOnlyBorrowsReceivedStorage)
{
  auto io = kj::setupAsyncIo();
  auto pipe = io.provider->newTwoWayPipe();
  auto server_network = rpp::make_rpc_network(*pipe.ends[0], Side::SERVER);
  Reader::Client service = kj::heap<Echo>();
  capnp::RpcSystem<VatId> server(*server_network, service);
  auto network = rpp::make_rpc_network(*pipe.ends[1], Side::CLIENT);
  capnp::RpcSystem<VatId> client(*network, nullptr);
  auto endpoint = client.bootstrap(VatId::Reader()).castAs<Reader>();
  auto request = endpoint.readSampleRequest();
  auto cells = request.initSample().initCells(rpp::RPC_MIN_BORROW_BYTES);
  cells[0] = 77;
  EXPECT_FALSE(rpp::try_write_rpc_data(request, capnp::Data::Reader(cells), [&](auto bytes) {
      request.adoptCells(kj::mv(bytes));
      }));
  auto reply = request.send().wait(io.waitScope);
  auto next = endpoint.readSampleRequest();
  auto received = reply.getSample().getCells();
  EXPECT_TRUE(rpp::try_write_rpc_data(next, received, [&](auto bytes) {
      next.adoptCells(kj::mv(bytes));
      }));
  EXPECT_EQ(next.asReader().getCells().begin(), received.begin());
}

TEST(RpcData, EchoSurvivesEarlyReleaseAndPreservesFields)
{
  auto io = kj::setupAsyncIo();
  auto pipe = io.provider->newTwoWayPipe();
  auto network = rpp::make_rpc_network(*pipe.ends[0], Side::SERVER);
  Reader::Client service = kj::heap<Echo>();
  capnp::RpcSystem<VatId> server(*network, service);
  capnp::TwoPartyClient client(*pipe.ends[1]);
  auto endpoint = client.bootstrap().castAs<Reader>();
  constexpr auto threshold = rpp::RPC_MIN_BORROW_BYTES;
  constexpr std::size_t one_mib = 1024 * 1024;
  for (auto size : {threshold / 2, threshold - sizeof(capnp::word), threshold,
      threshold + 1, one_mib, threshold / 2})
  {
    auto request = endpoint.readSampleRequest();
    auto sample = request.initSample();
    sample.setLabel("sample");
    sample.initValues(1).set(0, 123);
    auto cells = sample.initCells(size);
    std::fill(cells.begin(), cells.end(), 0x5a);
    auto response = request.send().wait(io.waitScope);
    EXPECT_EQ(response.getCells().size(), size);
    auto result = response.getSample();
    EXPECT_EQ(result.getLabel(), "sample");
    EXPECT_EQ(result.getValues()[0], 123u);
    auto bytes = result.getCells();
    ASSERT_EQ(bytes.size(), size);
    EXPECT_TRUE(std::all_of(bytes.begin(), bytes.end(), [](auto byte) {return byte == 0x5a;}));
  }
}
}  // namespace
