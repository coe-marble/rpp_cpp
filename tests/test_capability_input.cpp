#include <gtest/gtest.h>
#include <kj/async-io.h>

#include <rpp_cpp/child_process.hpp>
#include <rpp_cpp/data_manager.hpp>
#include <rpp_cpp/network_utils.hpp>
#include <rpp_cpp/plugin_loader.hpp>
#include <rpp_cpp/rpc_control_service.hpp>
#include <rpp_plugin_types/test_capability/CapabilityConsumer_Adapter_Client.hpp>
#include <rpp_plugin_types/test_capability/CapabilityConsumer_Adapter_Server.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

namespace
{
using test_capability::CapabilityConsumer;
using test_capability::ValueReader;
using rpp_schema::test_capability::Sample;

class TestReader final : public ValueReader
{
public:
  explicit TestReader(std::uint32_t value)
  : value_(value)
  {}

  std::uint32_t getValue() override {return value_;}

  std::tuple<Sample::Const, rpp::ListConst<std::uint32_t>, rpp::DataConst, std::string>
  readSample(
    Sample::Const sample, rpp::ListConst<std::uint32_t> values,
    rpp::DataConst cells, std::string label) override
  {
    return {std::move(sample), std::move(values), std::move(cells), std::move(label)};
  }

private:
  std::uint32_t value_;
};

auto read_sample(CapabilityConsumer & plugin)
{
  Sample sample;
  sample.label() = "fixture";
  auto nested_values = sample.values();
  nested_values.resize(1);
  nested_values[0] = 31U;
  auto nested_cells = sample.cells();
  nested_cells.resize(1);
  nested_cells[0] = 62;
  rpp::List<std::uint32_t> values(1);
  values[0] = 47U;
  rpp::Data cells(1);
  cells[0] = 91;
  return plugin.readBoundSample(
    Sample::Const(std::move(sample)), values, cells, std::string("grid\0query", 10));
}

class CapabilityInputTest : public testing::Test
{
protected:
  void SetUp() override {rpp::RPP_HOME = AUTOGEN_RPP_HOME;}

  auto load_consumer()
  {
    rpp::RppDataManager data(AUTOGEN_RPP_HOME);
    return rpp::load_cpp_plugin_from_shared_library<CapabilityConsumer>(
      data.get_plugin_info_from_lib("test_capability::ReaderConsumer"));
  }
};

TEST_F(CapabilityInputTest, StandaloneNativePluginRetainsItsInput)
{
  auto plugin = load_consumer();
  auto reader = std::make_shared<TestReader>(42);
  std::weak_ptr<ValueReader> lifetime = reader;
  plugin->bindReader(std::move(reader));
  EXPECT_FALSE(lifetime.expired());
  EXPECT_EQ(plugin->readBoundValue(), 42U);
  ASSERT_NE(plugin->getReader(), nullptr);
  auto snapshot = plugin->copyReader();
  ASSERT_NE(snapshot, nullptr);
  EXPECT_EQ(snapshot->getValue(), 42U);
  auto [sample, values, cells, label] = read_sample(*plugin);
  EXPECT_EQ(sample.label(), "fixture");
  ASSERT_EQ(sample.values().size(), 1U);
  ASSERT_EQ(sample.cells().size(), 1U);
  ASSERT_EQ(values.size(), 1U);
  ASSERT_EQ(cells.size(), 1U);
  EXPECT_EQ(sample.values()[0], 31U);
  EXPECT_EQ(sample.cells()[0], 62);
  EXPECT_EQ(values[0], 47U);
  EXPECT_EQ(cells[0], 91);
  EXPECT_EQ(label, std::string("grid\0query", 10));

  EXPECT_TRUE(plugin->on_cleanup().success);
  EXPECT_TRUE(lifetime.expired());
  EXPECT_EQ(plugin->getReader(), nullptr);
}

TEST_F(CapabilityInputTest, RemotePluginCanCallRetainedReaderOverTheConnection)
{
  auto io = kj::setupAsyncIo();
  const auto port = get_available_port();
  auto server = rpp::load_plugin_adapter_server<CapabilityConsumer>(load_consumer());
  server->start_adapter_server__(io, "127.0.0.1", port);
  auto connection = std::make_unique<rpp::RppRuntimeClientContext>(
    "127.0.0.1", port, std::chrono::seconds(5), &io);
  auto client = rpp::load_plugin_adapter_client<CapabilityConsumer>();
  ASSERT_TRUE(client->connect_adapter_client__(*connection));

  auto reader = std::make_shared<TestReader>(42);
  std::weak_ptr<ValueReader> lifetime = reader;
  client->bindReader(std::move(reader));
  EXPECT_FALSE(lifetime.expired());
  EXPECT_EQ(client->readBoundValue(), 42U);
  client->bindReader(std::make_shared<TestReader>(73));
  EXPECT_EQ(client->readBoundValue(), 73U);
  auto snapshot = client->copyReader();
  ASSERT_NE(snapshot, nullptr);
  EXPECT_EQ(snapshot->getValue(), 73U);
  auto forwarded = client->getReader();
  ASSERT_NE(forwarded, nullptr);
  EXPECT_EQ(forwarded->getValue(), 73U);

  auto [nested_values, nested_cells, values, cells, label] = [&client] {
      auto [sample, values, cells, label] = read_sample(*client);
      EXPECT_EQ(sample.label(), "fixture");
      return std::make_tuple(sample.values(), sample.cells(), values, cells, label);
    }();
  client->bindReader(nullptr);
  EXPECT_EQ(client->getReader(), nullptr);
  EXPECT_EQ(snapshot->getValue(), 73U);
  snapshot.reset();
  forwarded.reset();
  server->close_adapter_server__();
  EXPECT_THROW(client->readBoundValue(), kj::Exception);
  client.reset();
  connection.reset();
  ASSERT_EQ(nested_values.size(), 1U);
  ASSERT_EQ(nested_cells.size(), 1U);
  ASSERT_EQ(values.size(), 1U);
  ASSERT_EQ(cells.size(), 1U);
  EXPECT_EQ(nested_values[0], 31U);
  EXPECT_EQ(nested_cells[0], 62);
  EXPECT_EQ(values[0], 47U);
  EXPECT_EQ(cells[0], 91);
  EXPECT_EQ(label, std::string("grid\0query", 10));
}

TEST_F(CapabilityInputTest, PythonServerAcceptsAndReturnsADifferentInterface)
{
  const std::string host = "127.0.0.1";
  const auto port = get_available_port();
  const std::string plugin_name = "test_capability::ReaderConsumerPy";
  rpp::ChildProcess process({
      "rpp_component_server_python", "--host", host, "--port", std::to_string(port),
      "--home", AUTOGEN_RPP_HOME, "--plugin", plugin_name, "--path",
      TEST_DATA_DIR "/test_component_capability_py", "--conn", "reader",
    });
  process.start();

  {
    rpp::RppRuntimeClientContext connection(host, port, std::chrono::seconds(5));
    auto client = rpp::load_plugin_adapter_client<CapabilityConsumer>("reader", "reader");
    ASSERT_TRUE(client->connect_adapter_client__(connection));
    client->bindReader(std::make_shared<TestReader>(61));
    EXPECT_EQ(client->readBoundValue(), 61U);
    auto snapshot = client->copyReader();
    auto forwarded = client->getReader();
    ASSERT_NE(snapshot, nullptr);
    ASSERT_NE(forwarded, nullptr);
    client->bindReader(nullptr);
    EXPECT_EQ(client->getReader(), nullptr);
    client.reset();
    EXPECT_EQ(snapshot->getValue(), 61U);
    EXPECT_EQ(forwarded->getValue(), 61U);
    snapshot.reset();
    forwarded.reset();

    rpp::RpcControlClient runtime(connection);
    runtime.shutdown();
  }  // The Python host starts shutdown when this RPC connection closes.
  EXPECT_EQ(process.wait(std::chrono::seconds(5)), 0);
}
}  // namespace
