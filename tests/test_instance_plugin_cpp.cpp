#include "support/runtime_test_helpers.hpp"
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <kj/async-io.h>
#include <kj/debug.h>
#include "gtest/gtest.h"
#include "rpp_cpp/plugin.hpp"
#include "rpp_cpp/data_model.hpp"
#include "rpp_cpp/data_manager.hpp"
#include "rpp_cpp/plugin_loader.hpp"
#include "rpp_cpp/rpc_control_service.hpp"
#include "rpp_cpp/network_utils.hpp"
#include "rpp_cpp/rpp_server_host.hpp"
#include "rpp_cpp/runtime.hpp"
#include "rpp_cpp/component_runtime_builder.hpp"
#include "rpp_cpp/child_process.hpp"
#include "rpp_cpp/component_call_executor.hpp"

#include "rpp_plugin_types/rpp_testing/MotionController2D.hpp"
#include "rpp_plugin_types/rpp_testing/MotionController2D_Adapter_Client.hpp"
#include "rpp_plugin_types/rpp_testing/MotionController2D_Adapter_Server.hpp"
#include "rpp_plugin_types/rpp_testing/DisturbanceGenerator2D.hpp"
#include "rpp_plugin_types/rpp_testing/TestInterfaceAll.hpp"
#include "rpp_plugin_types/rpp_testing/TestInterfaceAll_Adapter_Client.hpp"
#include "rpp_plugin_types/rpp_testing/TestInterfaceAll_Adapter_Server.hpp"
#include <nlohmann/json.hpp>
#include <thread>
#include <atomic>

TEST(ListDefinitions, EmptyAndPopulatedListsReportTheirSize)
{
  rpp::List<double> values;
  rpp::List<bool> flags;
  EXPECT_TRUE(values.empty());
  EXPECT_TRUE(flags.empty());
  EXPECT_EQ(values.size(), 0u);
  EXPECT_EQ(flags.size(), 0u);

  values.resize(2);
  flags.resize(3);
  EXPECT_EQ(values.size(), 2u);
  EXPECT_EQ(flags.size(), 3u);
}

TEST(ListDefinitions, ElementAssignmentCopiesValuesWithoutRebindingTheProxy)
{
  rpp::List<double> values;
  values.resize(2);
  values[0] = 3.5;
  values[1] = values[0];
  const auto & result = values;
  EXPECT_DOUBLE_EQ(result[1], 3.5);

  auto source = values[0];
  auto destination = values[1];
  destination = source;
  destination = 7.0;
  EXPECT_DOUBLE_EQ(result[0], 3.5);
  EXPECT_DOUBLE_EQ(result[1], 7.0);

  rpp::List<bool> flags;
  flags.resize(2);
  flags[0] = true;
  flags[1] = flags[0];
  const auto & flag_result = flags;
  EXPECT_TRUE(flag_result[1]);
}

TEST(ListDefinitions, TextElementsSupportAssignmentFromAnotherElement)
{
  capnp::MallocMessageBuilder message;
  rpp::List<std::string> values(message.initRoot<capnp::List<capnp::Text>>(2), message);
  values[0] = std::string("buffered state");
  values[1] = values[0];
  const auto & result = values;
  EXPECT_EQ(result[1], "buffered state");
}


TEST(DataModelTest, ComponentRecordParsesMultipleSubcomponentsInOneSlot)
{
    const auto description =
    nlohmann::json::parse(
    R"({
        "Id": "parent-id",
        "Subcomponents": {
            "controllers": [
                {
                    "Id": "first-id",
                    "PluginName": "test::First"
                },
                {
                    "Id": "second-id",
                    "PluginName": "test::Second"
                }
            ]
        }
    })");

    const auto record =
    rpp::ComponentRecord::from_json(description, "/parts/parent-id");

    const auto & controllers = record.subcomponents.at("controllers");
    ASSERT_EQ(controllers.size(), 2U);
    EXPECT_EQ(controllers[0].id, "first-id");
    EXPECT_EQ(controllers[1].id, "second-id");
}

TEST(DataModelTest, ScriptDescriptionParsesConfigurations)
{
    const auto description_json =
    nlohmann::json::parse(
    R"({
        "Configurations": {
            "Default": {
                "Components": {
                    "controllers": [{
                        "Id": "controller-id",
                        "PluginName": "test::Controller"
                    }]
                }
            }
        },
        "ActiveConfiguration": "Default"
    })");

    const auto description = rpp::ScriptDescription::from_json(
        description_json, "/workspace/.rppws/script_descriptions/example.json");

    EXPECT_EQ(description.active_configuration, "Default");
    const auto & controllers = description.configurations.at("Default").at(
        "controllers");
    ASSERT_EQ(controllers.size(), 1U);
    EXPECT_EQ(controllers.front().id, "controller-id");
    EXPECT_EQ(controllers.front().plugin_name, "test::Controller");
}

TEST(ComponentCallExecutorTest, RunsCallsAndPropagatesErrors)
{
    rpp::ComponentCallExecutor executor;
    executor.start();

    const auto caller_thread = std::this_thread::get_id();
    EXPECT_NE(executor.call([](kj::AsyncIoContext &) {
      return std::this_thread::get_id();
    }), caller_thread);

    bool void_call_completed = false;
    executor.call([&void_call_completed](kj::AsyncIoContext &) {
      void_call_completed = true;
    });
    EXPECT_TRUE(void_call_completed);

    EXPECT_THROW(executor.call([](kj::AsyncIoContext &) -> int {
      throw std::logic_error("expected failure");
    }), std::logic_error);

    EXPECT_THROW(executor.call([&executor](kj::AsyncIoContext &) {
      executor.call([](kj::AsyncIoContext &) {});
    }), std::runtime_error);

    executor.stop();
    EXPECT_THROW(executor.call([](kj::AsyncIoContext &) {}), std::runtime_error);
}

TEST(ComponentCallExecutorTest, DisconnectedPeerFailsTheCallAndLeavesExecutorUsable)
{
  rpp::ComponentCallExecutor executor;
  executor.start();
  const auto lost_call = [](kj::AsyncIoContext & io) {
      rpp::runtime::PluginRuntime::Client peer(
        KJ_EXCEPTION(DISCONNECTED, "Component host exited"));
      rpp::wait_for_rpc_response(peer.pingRequest().send(), io.waitScope);
    };
  EXPECT_THROW(executor.call(lost_call), std::runtime_error);
  EXPECT_EQ(executor.call([](kj::AsyncIoContext &) {return 42;}), 42);
}

#ifndef _WIN32
TEST(ChildProcessTest, OnlyConfirmedExitProvidesAReusableStatus)
{
  rpp::ChildProcess child({"/bin/sleep", "60"});
  EXPECT_FALSE(child.try_wait().has_value());
  child.start();
  EXPECT_FALSE(child.try_wait().has_value());
  child.kill();
  const auto status = child.try_wait(std::chrono::seconds(2));
  ASSERT_TRUE(status.has_value());
  EXPECT_NE(*status, 0);
  EXPECT_EQ(child.try_wait(), status);
  EXPECT_EQ(child.wait(), *status);
}
#endif

TEST(ComponentCallExecutorTest, RetainedResponseLivesUntilReleasedByCaller)
{
  struct Response
  {
    std::atomic<int> * destructions;

    explicit Response(std::atomic<int> & value)
    : destructions(&value) {}
    Response(const Response &) = delete;
    Response & operator=(const Response &) = delete;
    Response(Response && other) noexcept
    : destructions(std::exchange(other.destructions, nullptr)) {}
    ~Response()
    {
      if (destructions) {++*destructions;}
    }
  };

  std::atomic<int> destructions{0};
  rpp::ComponentCallExecutor executor;
  executor.start();
  auto response = executor.call([&](kj::AsyncIoContext &) {
        return executor.retain(Response(destructions));
      });
  EXPECT_EQ(destructions.load(), 0);

  response.reset();
  // Destruction from this test thread is queued back to the RPC worker.
  executor.call([](kj::AsyncIoContext &) {});
  EXPECT_EQ(destructions.load(), 1);
  executor.stop();
}


class NativePluginTest : public ::testing::Test {

public:
  static std::string test_lib;
  static std::string rpp_home_dir;
  static std::string test_data_dir;
  static std::unique_ptr<rpp::RppDataManager> data_manager;
  static bool initialization_successful;

protected:
  static void SetUpTestSuite()
  {
    rpp_home_dir = std::getenv("RPP_HOME");
    rpp::RPP_HOME = rpp_home_dir;
    test_data_dir = std::getenv("TEST_DATA_DIR");
    test_lib = "test_lib";
    data_manager = std::make_unique<rpp::RppDataManager>(rpp_home_dir);
    const auto fixture = data_manager->get_plugin_info_from_lib("test_lib::DataInterfaceCpp");
    ASSERT_NO_THROW((void)rpp::load_cpp_plugin_component_spec(fixture))
      << "Regenerate the test fixture with rpp_testing/scripts/build_rpp_autogen.sh --local.";
    initialization_successful = true;
  }

  static void TearDownTestSuite()
  {
        // std::filesystem::remove_all(tmp_dir);
  }

  void thread_run(
    rpp::ServerAdapter * server_adapter,
    std::atomic<bool> * server_ready, std::atomic<bool> * shutdown,
    const std::string & host, uint16_t port)
  {
    auto io = kj::setupAsyncIo();

    server_adapter->start_adapter_server__(io, host, port);

    server_ready->store(true);

    auto & timer = io.provider->getTimer();
    std::function<kj::Promise<void>()> checkShutdown;
    checkShutdown = [&]() -> kj::Promise<void> {
        if (shutdown->load()) {
          return kj::READY_NOW;
        }
        return timer.afterDelay(10 * kj::MILLISECONDS)
               .then(checkShutdown);
      };
    checkShutdown().wait(io.waitScope);
    server_adapter->close_adapter_server__();
  }
};

std::unique_ptr<rpp::RppDataManager> NativePluginTest::data_manager = nullptr;
std::string NativePluginTest::test_lib = "";
std::string NativePluginTest::test_data_dir = "";
std::string NativePluginTest::rpp_home_dir = "";
bool NativePluginTest::initialization_successful = false;

class PythonAdapterTest : public NativePluginTest {};


void check_all_interface_types_plugin_call(
  rpp_testing::TestInterfaceAll * plugin_client, const std::string & expected_text = "fixture")
{
  ASSERT_TRUE(plugin_client != nullptr);

  plugin_client->funcEmpty();

  auto double_result = plugin_client->funcWithSimpleParams(2, true);

  ASSERT_DOUBLE_EQ(double_result, 4.0);

  auto test_struct1 = rpp_schema::rpp_testing::TestStruct1();
  test_struct1.x() = 1.0;
  test_struct1.y() = 2.0;
  test_struct1.theta() = 3.0;

  auto test_struct2 = rpp_schema::rpp_testing::TestStruct2();
  test_struct2.linear() = 4.0;
  test_struct2.angular() = 5.0;
  test_struct2.struct1().x() = 2.0;
  test_struct2.struct1().y() = 3.0;
  test_struct2.struct1().theta() = 4.0;

  ASSERT_DOUBLE_EQ(test_struct2.struct1().x(), 2.0);
  ASSERT_DOUBLE_EQ(test_struct2.struct1().y(), 3.0);
  ASSERT_DOUBLE_EQ(test_struct2.struct1().theta(), 4.0);

  auto test_struct_ret = plugin_client->funcWithStructParam(test_struct1, test_struct2);

  ASSERT_DOUBLE_EQ(test_struct_ret.x(), 5.0);
  ASSERT_DOUBLE_EQ(test_struct_ret.y(), 7.0);

  rpp::List<double> list_param;
  list_param.resize(3);
  list_param[0] = 1.0;
  list_param[1] = 2.0;

  rpp_schema::rpp_testing::TestStruct1::List list_struct_param;
  list_struct_param.resize(2);
  list_struct_param[0].x() = 1.0;
  list_struct_param[0].y() = 2.0;
  list_struct_param[1].x() = 3.0;
  list_struct_param[1].y() = 4.0;

  auto list_result = plugin_client->funcWithListParam(list_param, list_struct_param);

  ASSERT_EQ(list_result.size(), 5);
  ASSERT_DOUBLE_EQ(list_result[0], 1.0);
  ASSERT_DOUBLE_EQ(list_result[1], 2.0);
  ASSERT_DOUBLE_EQ(list_result[2], 0.0);
  ASSERT_DOUBLE_EQ(list_result[3], 3.0);
  ASSERT_DOUBLE_EQ(list_result[4], 7.0);


  auto list_struct_result = plugin_client->funcWithListOfStructParam(list_struct_param);

  ASSERT_EQ(list_struct_result.size(), 2);
  ASSERT_DOUBLE_EQ(list_struct_result[0].linear(), 3.0);
  ASSERT_DOUBLE_EQ(list_struct_result[0].angular(), 0.0);
  ASSERT_DOUBLE_EQ(list_struct_result[1].linear(), 7.0);
  ASSERT_DOUBLE_EQ(list_struct_result[1].angular(), 0.0);


  auto [double_val, bool_val] = plugin_client->funcWithMultipleSimpleReturns();

  ASSERT_DOUBLE_EQ(double_val, 3.14);
  ASSERT_TRUE(bool_val);

  auto [struct1_val, struct2_val] = plugin_client->funcWithMultipleStructReturns();

  ASSERT_DOUBLE_EQ(struct1_val.x(), 1.0);
  ASSERT_DOUBLE_EQ(struct1_val.y(), 2.0);
  ASSERT_DOUBLE_EQ(struct2_val.linear(), 4.0);
  ASSERT_DOUBLE_EQ(struct2_val.angular(), 5.0);
  ASSERT_DOUBLE_EQ(struct2_val.struct1().x(), 2.0);
  ASSERT_DOUBLE_EQ(struct2_val.struct1().y(), 3.0);

  auto [list_double_val, list_struct_val] = plugin_client->funcWithMultipleListReturns();

  ASSERT_EQ(list_double_val.size(), 3);
  ASSERT_EQ(list_struct_val.size(), 2);

  ASSERT_DOUBLE_EQ(list_double_val[0], 1.0);
  ASSERT_DOUBLE_EQ(list_double_val[1], 2.0);
  ASSERT_DOUBLE_EQ(list_double_val[2], 3.0);

  ASSERT_DOUBLE_EQ(list_struct_val[0].x(), 4.0);
  ASSERT_DOUBLE_EQ(list_struct_val[0].y(), 5.0);
  ASSERT_DOUBLE_EQ(list_struct_val[1].x(), 7.0);
  ASSERT_DOUBLE_EQ(list_struct_val[1].y(), 8.0);

  EXPECT_EQ(plugin_client->funcWithTextReturn(), expected_text);
  auto data = plugin_client->funcWithDataReturn();
  ASSERT_EQ(data.size(), 2U);
  EXPECT_EQ(data[0], 17);
  EXPECT_EQ(data[1], 81);
}

void check_remote_result_lifetimes(rpp_testing::TestInterfaceAll * plugin_client)
{
  rpp_schema::rpp_testing::TestStruct1::List input;
  input.resize(2);
  input[0].x() = 1.0;
  input[0].y() = 2.0;
  input[1].x() = 3.0;
  input[1].y() = 4.0;

  // The returned struct and its shallow copy must retain the RPC response after
  // the containing list and the generated call result have gone out of scope.
  auto retained = [&] {
      auto response = plugin_client->funcWithListOfStructParam(input);
      EXPECT_EQ(response.size(), 2U);
      return response[0];
    }();
  const auto retained_copy = retained.shallow_copy();
  EXPECT_DOUBLE_EQ(retained.linear(), 3.0);
  EXPECT_DOUBLE_EQ(retained_copy.angular(), 0.0);

  // A nested struct must receive the same retained response owner when it
  // escapes its parent result as well.
  auto nested = [&] {
      auto response = plugin_client->funcWithListOfStructParam(input);
      return response[1].struct1();
    }();
  EXPECT_DOUBLE_EQ(nested.x(), 6.0);
  EXPECT_DOUBLE_EQ(nested.y(), 8.0);
}

TEST_F(NativePluginTest, TestDataInterface) {
    std::string plugin_name = "test_lib::DataInterfaceCpp";

    rpp::PluginInfo plugin_info =
    NativePluginTest::data_manager->get_plugin_info_from_lib(plugin_name);

    auto plugin =
    rpp::load_cpp_plugin_from_shared_library
    <rpp_testing::DisturbanceGenerator2D>(plugin_info);

    ASSERT_TRUE(plugin != nullptr);

    auto data = plugin->getData();

    ASSERT_EQ(data.size(), 5);
    ASSERT_EQ(data[0], 1);
    ASSERT_EQ(data[1], 2);
    ASSERT_EQ(data[2], 3);
    ASSERT_EQ(data[3], 4);
    ASSERT_EQ(data[4], 5);

    bool set_result = plugin->setData(data);

    ASSERT_TRUE(set_result);

    // Test with incorrect data
    rpp::Data incorrect_data;
    incorrect_data.resize(4); // Incorrect size
    set_result = plugin->setData(incorrect_data);
    ASSERT_FALSE(set_result);
}


TEST_F(NativePluginTest, TestMsgAsStruct) {
    // Create PluginInfo for the C++ plugin

    rpp_testing::MotionController2D::Odometry2D odom_msg;

    odom_msg.pose().position().x() = 6.0;
    odom_msg.pose().position().y() = 2.0;
    odom_msg.pose().yaw() = 1.57;

    auto native_struct = odom_msg.pose().as_struct();
    ASSERT_DOUBLE_EQ(native_struct.position.x, 6.0);
    ASSERT_DOUBLE_EQ(native_struct.position.y, 2.0);
    ASSERT_DOUBLE_EQ(native_struct.yaw, 1.57);

    native_struct.position.x = 10.0;
    native_struct.position.y = 5.0;
    native_struct.yaw = 3.14;
}


TEST_F(NativePluginTest, TestInstanceByGenericInterface) {

    std::string plugin_name = "test_lib::ComponentPluginSimpleCpp";

    rpp::PluginInfo plugin_info =
    NativePluginTest::data_manager->get_plugin_info_from_lib(plugin_name);

    auto instance = rpp::load_cpp_plugin_from_shared_library<rpp::Plugin>(plugin_info);
    ASSERT_TRUE(instance != nullptr);
    rpp_testing::MotionController2D * motion_controller =
    dynamic_cast<rpp_testing::MotionController2D *>(instance.get());

    ASSERT_TRUE(motion_controller != nullptr);

}

TEST_F(NativePluginTest, TestSimpleInstancePlugin) {
    // Create PluginInfo for the C++ plugin

    // assert initialization in NativePluginTest::SetUpTestSuite() was successful

    std::string plugin_name = "test_lib::ComponentPluginSimpleCpp";

    rpp::PluginInfo plugin_info =
    NativePluginTest::data_manager->get_plugin_info_from_lib(plugin_name);

    auto plugin =
    rpp::load_cpp_plugin_from_shared_library
    <rpp_testing::MotionController2D>(plugin_info);

    auto logger = std::make_shared<rpp::RppLogger>(
        rpp::LoggerOptions{rpp::LogLevel::DEBUG, "test_simple_instance_plugin"});
    auto context = rpp::ComponentRuntimeAccess::with_logger_and_parameters(
        logger, {{"validate_threshold", 5.0}});
    plugin->configure(context.get_context()).require_success("on_configure");

    auto parameter_desc = rpp::load_cpp_plugin_parameters_description(plugin_info);

    ASSERT_TRUE(parameter_desc != nullptr);

    auto components_desc = rpp::load_cpp_plugin_component_spec(plugin_info);

    ASSERT_TRUE(components_desc == nullptr);

    rpp_testing::MotionController2D::Odometry2D odom_msg;

    odom_msg.pose().position().x() = 1.0;
    odom_msg.pose().position().y() = 2.0;
    odom_msg.pose().yaw() = 1.57;

    auto vector = plugin->step(odom_msg, 0.1);

    ASSERT_DOUBLE_EQ(vector.x(), 3.0);
    ASSERT_DOUBLE_EQ(vector.y(), 1.0);


    bool is_valid = plugin->validate(odom_msg.as_const());

    ASSERT_FALSE(is_valid);
    odom_msg.pose().position().x() = 6.0;

    // works with implicit conversion to Const
    ASSERT_TRUE(plugin->validate(odom_msg));
}

TEST_F(NativePluginTest, TestAllInterfaceTypesInstancePlugin) {
  std::string plugin_name = "test_lib::AllInterfaceTypesCpp";

  rpp::PluginInfo plugin_info =
    NativePluginTest::data_manager->get_plugin_info_from_lib(plugin_name);

  auto plugin =
    rpp::load_cpp_plugin_from_shared_library
    <rpp_testing::TestInterfaceAll>(plugin_info);

  check_all_interface_types_plugin_call(plugin.get());
  auto returned = plugin->funcWithInterfaceReturn();
  ASSERT_NE(returned.get(), plugin.get());
  plugin.reset();
  check_all_interface_types_plugin_call(returned.get(), "returned fixture");
}


TEST_F(NativePluginTest, TestPluginAdapterLocal)
{
    std::string host = "127.0.0.1";
    uint16_t port = get_available_port();
    std::string plugin_name = "test_lib::ComponentPluginSimpleCpp";
    std::atomic<bool> server_ready(false);
    std::atomic<bool> shutdown(false);

    std::thread server_thread([&]() {
      rpp::PluginInfo plugin_info =
      NativePluginTest::data_manager->get_plugin_info_from_lib(plugin_name);
      ASSERT_TRUE(plugin_info.plugin_name == plugin_name);

      auto instance =
      rpp::load_cpp_plugin_from_shared_library
      <rpp_testing::MotionController2D>(plugin_info);

      auto odom_msg = rpp_testing::MotionController2D::Odometry2D();
      odom_msg.pose().position().x() = 6.0;

      auto is_valid = instance->validate(odom_msg);
      ASSERT_TRUE(is_valid);

      auto server_adapter =
      rpp::load_plugin_adapter_server<rpp_testing::MotionController2D>(
                std::move(instance));
      try {
        thread_run(server_adapter.get(), &server_ready, &shutdown, host, port);
      } catch (const std::exception & e) {
        FAIL() << "Exception in server thread: " << e.what();
      } catch (...) {
        FAIL() << "Unknown exception in server thread.";
      }
    });

    int max_wait_time_ms = 1000; // Maksimalno vrijeme čekanja u milisekundama
    while (!server_ready) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    max_wait_time_ms -= 10;
    if (max_wait_time_ms <= 0) {
      FAIL() << "Server not ready after waiting for 1 second.";
    }
    }

    auto plugin_client = \
    rpp::load_plugin_adapter_client<rpp_testing::MotionController2D>();

    ASSERT_TRUE(plugin_client != nullptr);

    rpp::ComponentCallExecutor client_executor;
    client_executor.start();
    auto context = client_executor.call([&](kj::AsyncIoContext & io) {
        return std::make_unique<rpp::RppRuntimeClientContext>(
            host, port, std::chrono::seconds(5), &io);
    });
    ASSERT_TRUE(client_executor.call([&](kj::AsyncIoContext &) {
      return plugin_client->connect_adapter_client__(
            *context, std::ref(client_executor));
    }));

    rpp_testing::MotionController2D::Odometry2D odom_msg;
    odom_msg.pose().position().x() = 1.0;
    odom_msg.pose().position().y() = 2.0;
    odom_msg.pose().yaw() = 4;

    bool is_valid = plugin_client->validate(odom_msg);

    ASSERT_FALSE(is_valid);

    odom_msg.pose().position().x() = 6.0;

    is_valid = plugin_client->validate(odom_msg);

    ASSERT_TRUE(is_valid);

    client_executor.call([&](kj::AsyncIoContext &) {
      plugin_client.reset();
      context.reset();
    });
    client_executor.stop();
    shutdown.store(true);
    server_thread.join();
}


TEST_F(NativePluginTest, TestPluginAdapterLocalWithAllInterfaceTypes)
{
  std::string host = "127.0.0.1";
  uint16_t port = get_available_port();
  std::string plugin_name = "test_lib::AllInterfaceTypesCpp";
  std::atomic<bool> server_ready(false);
  std::atomic<bool> shutdown(false);

  std::thread server_thread([&]() {
      // Kreiramo stvarni plugin i omotamo ga u server adapter
      rpp::PluginInfo plugin_info =
      NativePluginTest::data_manager->get_plugin_info_from_lib(plugin_name);
      ASSERT_TRUE(plugin_info.plugin_name == plugin_name);

      auto instance =
      rpp::load_cpp_plugin_from_shared_library
      <rpp_testing::TestInterfaceAll>(plugin_info);

      auto server_adapter =
      rpp::load_plugin_adapter_server<rpp_testing::TestInterfaceAll>(
              std::move(instance));
      try {
        thread_run(server_adapter.get(), &server_ready, &shutdown, host, port);
      } catch (const std::exception & e) {
        FAIL() << "Exception in server thread: " << e.what();
      } catch (...) {
        FAIL() << "Unknown exception in server thread.";
      }
    });

  int max_wait_time_ms = 1000; // Maksimalno vrijeme čekanja u milisekundama
  while (!server_ready) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    max_wait_time_ms -= 10;
    if (max_wait_time_ms <= 0) {
      FAIL() << "Server not ready after waiting for 1 second.";
    }
  }

  auto plugin_client = \
    rpp::load_plugin_adapter_client<rpp_testing::TestInterfaceAll>();

  ASSERT_TRUE(plugin_client != nullptr);

  rpp::ComponentCallExecutor client_executor;
  client_executor.start();
  auto context = client_executor.call([&](kj::AsyncIoContext & io) {
        return std::make_unique<rpp::RppRuntimeClientContext>(
          host, port, std::chrono::seconds(5), &io);
  });
  ASSERT_TRUE(client_executor.call([&](kj::AsyncIoContext &) {
      return plugin_client->connect_adapter_client__(
          *context, std::ref(client_executor));
  }));

  check_all_interface_types_plugin_call(plugin_client.get());
  check_remote_result_lifetimes(plugin_client.get());
  auto returned = plugin_client->funcWithInterfaceReturn();

  client_executor.call([&](kj::AsyncIoContext &) {
      plugin_client.reset();
  });
  check_all_interface_types_plugin_call(returned.get(), "returned fixture");

  client_executor.call([&](kj::AsyncIoContext &) {
      returned.reset();
      context.reset();
  });
  client_executor.stop();
  shutdown.store(true);
  server_thread.join();
}


TEST_F(NativePluginTest, TestPluginAdapterLocalWithStringPluginName) {

    std::string plugin_name = "test_lib::ComponentPluginSimpleCpp";
    std::string host = "127.0.0.1";
    uint16_t port = get_available_port();

    rpp::PluginInfo plugin_info =
    NativePluginTest::data_manager->get_plugin_info_from_lib(plugin_name);

    std::atomic<bool> server_ready(false);
    std::atomic<bool> shutdown(false);
    std::thread server_thread([&]() {
        // Kreiramo stvarni plugin i omotamo ga u server adapter
      ASSERT_TRUE(plugin_info.plugin_name == plugin_name);
      auto instance = rpp::load_cpp_plugin_from_shared_library(plugin_info);
      auto server_adapter = rpp::load_plugin_adapter_server(plugin_info, std::move(instance));
      thread_run(server_adapter.get(), &server_ready, &shutdown, host, port);
    });

    int max_wait_time_ms = 5000;
    while (!server_ready) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    max_wait_time_ms -= 10;
    if (max_wait_time_ms <= 0) {
      FAIL() << "Server not ready after waiting for 5 seconds.";
    }
    }
    auto plugin_client_raw = \
    rpp::load_plugin_adapter_client(plugin_info);
    ASSERT_TRUE(plugin_client_raw != nullptr);
    auto plugin_client = dynamic_cast<rpp_testing::MotionController2D *>(plugin_client_raw.get());
    ASSERT_TRUE(plugin_client != nullptr);

    rpp::ComponentCallExecutor client_executor;
    client_executor.start();
    auto context = client_executor.call([&](kj::AsyncIoContext & io) {
        return std::make_unique<rpp::RppRuntimeClientContext>(
            host, port, std::chrono::seconds(5), &io);
    });
    ASSERT_TRUE(client_executor.call([&](kj::AsyncIoContext &) {
      return plugin_client_raw->connect_adapter_client__(
            *context, std::ref(client_executor));
    }));

    rpp_testing::MotionController2D::Odometry2D odom_msg;
    odom_msg.pose().position().x() = 1.0;
    odom_msg.pose().position().y() = 2.0;
    odom_msg.pose().yaw() = 4;

    bool is_valid = plugin_client->validate(odom_msg);

    ASSERT_FALSE(is_valid);

    odom_msg.pose().position().x() = 6.0;

    is_valid = plugin_client->validate(odom_msg);
    ASSERT_TRUE(is_valid);

    client_executor.call([&](kj::AsyncIoContext &) {
      plugin_client_raw.reset();
      context.reset();
    });
    client_executor.stop();
    shutdown.store(true);
    server_thread.join();
}

TEST_F(PythonAdapterTest, TestPluginAdapterWithPythonPlugin) {

    std::string plugin_name = "test_lib::ComponentPluginSimplePy";
    std::string host = "127.0.0.1";
    uint16_t port = get_available_port();

    rpp::PluginInfo plugin_info =
    NativePluginTest::data_manager->get_plugin_info_from_lib(plugin_name);

    std::vector<std::string> command{
    "rpp_component_server_python", "--host", host,
    "--port", std::to_string(port), "--home", NativePluginTest::rpp_home_dir,
    "--plugin", plugin_name, "--path",
    NativePluginTest::test_data_dir + "/test_component_simple_py",
    "--conn", "test_connection",
    };

    rpp::ChildProcess process(command);
    process.start();

    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    auto plugin_client_raw = \
    rpp::load_plugin_adapter_client(plugin_info, "test_name", "test_connection");
    auto plugin_client = dynamic_cast<rpp_testing::MotionController2D *>(plugin_client_raw.get());
    ASSERT_TRUE(plugin_client != nullptr);

    auto context = std::make_unique<rpp::RppRuntimeClientContext>(
      host, port, std::chrono::seconds(5));
    ASSERT_TRUE(plugin_client_raw->connect_adapter_client__(*context));
    auto runtime_client = std::make_unique<rpp::RpcControlClient>(*context);

    rpp::params::Parameters applied;
    const auto overridden = runtime_client->override_parameters(
      "test_connection", rpp::params::Parameters({{"validate_threshold", 7}}), &applied);
    ASSERT_TRUE(overridden.success) << overridden.message;
    EXPECT_TRUE(std::holds_alternative<double>(applied.as_map().at("validate_threshold").value));
    EXPECT_DOUBLE_EQ(applied.get<double>("validate_threshold"), 7.0);

    auto configured = runtime_client->configure_component("test_connection");
    ASSERT_TRUE(configured.success) << configured.message;

    rpp_testing::MotionController2D::Odometry2D odom_msg;
    odom_msg.pose().position().x() = 1.0;
    odom_msg.pose().position().y() = 2.0;
    odom_msg.pose().yaw() = 4;

    bool is_valid = plugin_client->validate(odom_msg);

    ASSERT_FALSE(is_valid);

    odom_msg.pose().position().x() = 6.0;
    EXPECT_FALSE(plugin_client->validate(odom_msg));

    odom_msg.pose().position().x() = 8.0;
    is_valid = plugin_client->validate(odom_msg);

    auto cleaned = runtime_client->cleanup_component("test_connection");
    EXPECT_TRUE(cleaned.success) << cleaned.message;
    runtime_client->shutdown();
    runtime_client.reset();
    plugin_client_raw.reset();
    context.reset();
    try {
    process.wait(std::chrono::seconds(5));
    } catch (const std::exception &) {
    process.terminate();
    process.wait();
    ADD_FAILURE() << "Python component server did not exit within 5 seconds.";
    }

    ASSERT_TRUE(is_valid);
}

TEST_F(PythonAdapterTest, CallsReturnedPythonPlugin)
{
  const std::string plugin_name = "test_lib::AllInterfaceTypesPy";
  const std::string host = "127.0.0.1";
  const auto port = get_available_port();
  const std::string connection_name = "test_connection";
  const auto info = data_manager->get_plugin_info_from_lib(plugin_name);

  rpp::ChildProcess process({
    "rpp_component_server_python", "--host", host, "--port", std::to_string(port),
    "--home", rpp_home_dir, "--plugin", plugin_name, "--path",
    test_data_dir + "/test_component_all_interface_types_py", "--conn", connection_name,
  });
  process.start();

  {
    rpp::RppRuntimeClientContext context(host, port, std::chrono::seconds(5));
    auto root = rpp::load_plugin_adapter_client(info, "test_client", connection_name);
    ASSERT_TRUE(root->connect_adapter_client__(context));
    auto * plugin = dynamic_cast<rpp_testing::TestInterfaceAll *>(root.get());
    ASSERT_NE(plugin, nullptr);
    check_all_interface_types_plugin_call(plugin, "Python fixture");
    auto returned = plugin->funcWithInterfaceReturn();
    root.reset();
    check_all_interface_types_plugin_call(returned.get(), "returned Python fixture");

    returned.reset();
    rpp::RpcControlClient runtime(context);
    runtime.shutdown();
  }  // The Python host starts shutdown when this RPC connection closes.
  EXPECT_EQ(process.wait(std::chrono::seconds(5)), 0);
}

TEST_F(NativePluginTest, TestRpcControlServiceHostsComponentRuntime)
{
    const std::string host = "127.0.0.1";
    const uint16_t port = get_available_port();
    const auto component_path = NativePluginTest::test_data_dir + "/test_component_cpp";
    auto plugin_info = data_manager->get_plugin_info_from_lib(
      "test_lib::ComponentPluginComplexCpp");
    std::atomic<bool> server_ready(false);
    std::thread server_thread([&]() {
      rpp::ComponentRuntimeBuilder builder(*NativePluginTest::data_manager);
      rpp::ComponentServerRequest request;
      request.host = host;
      request.port = port;
      request.slots.push_back({
      "test_connection_name", "rpp_testing::MotionController2D",
      {{component_path, plugin_info.plugin_name}}});
      auto server_host = builder.build_component_server(request);
      server_ready.store(true);
      server_host->run();
      server_host->close().require_success("host shutdown");
    });

    int max_wait_time_ms = 3000;
    while (!server_ready.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    max_wait_time_ms -= 10;
    if (max_wait_time_ms <= 0) {
      FAIL() << "Server not ready after waiting for 3 seconds.";
    }
    }

    auto client_raw = rpp::load_plugin_adapter_client(
      plugin_info, "test_name", "test_connection_name");
    auto client = dynamic_cast<rpp_testing::MotionController2D *>(client_raw.get());
    ASSERT_TRUE(client != nullptr);

    rpp::ComponentCallExecutor client_executor;
    client_executor.start();
    auto context = client_executor.call([&](kj::AsyncIoContext & io) {
        return std::make_unique<rpp::RppRuntimeClientContext>(
        host, port, std::chrono::seconds(5), &io);
    });
    ASSERT_TRUE(client_executor.call([&](kj::AsyncIoContext &) {
      return client_raw->connect_adapter_client__(*context, std::ref(client_executor));
    }));
    auto runtime_client = client_executor.call([&](kj::AsyncIoContext &) {
        return std::make_unique<rpp::RpcControlClient>(*context);
    });

    auto configured = client_executor.call([&](kj::AsyncIoContext &) {
        return runtime_client->configure_component("test_connection_name");
    });
    ASSERT_TRUE(configured.success) << configured.message;

    rpp_testing::MotionController2D::Odometry2D odom_msg;
    odom_msg.pose().position().x() = 1.0;
    odom_msg.pose().position().y() = 2.0;
    odom_msg.pose().yaw() = 4;
    EXPECT_FALSE(client->validate(odom_msg));

    auto cleaned = client_executor.call([&](kj::AsyncIoContext &) {
        return runtime_client->cleanup_component("test_connection_name");
    });
    EXPECT_TRUE(cleaned.success) << cleaned.message;
    client_executor.call([&](kj::AsyncIoContext &) {runtime_client->shutdown();});
    client_executor.call([&](kj::AsyncIoContext &) {
      runtime_client.reset();
      client_raw.reset();
      context.reset();
    });
    client_executor.stop();
    server_thread.join();
}

RPP_PARAM_STRUCT(TestStruct1,
    RPP_MEMBER(int, width, 641),
    RPP_MEMBER(std::string, height, "481"),
    RPP_MEMBER(double, fps, 31.0)
)

RPP_PARAM_STRUCT(TestStruct2,
    RPP_MEMBER(TestStruct1, struct1, TestStruct1()),
    RPP_MEMBER(std::vector<int>, values, std::vector<int>{2, 3, 4})
)


TEST_F(NativePluginTest, ReloadHappyPathWorksAfterBuilderDestructionForBothPolicies)
{
  const auto check = [&](auto policy) {
      using Threading = decltype(policy);
      using Builder = rpp::BasicComponentRuntimeBuilder<Threading>;
      SCOPED_TRACE(Threading::concurrent ? "Concurrent" : "SingleThreaded");
      int admissions = 0;
      typename Builder::RegistrationValidators validators;
      validators["rpp_testing::MotionController2D"]["subcomponent1"] =
        [&](const auto & candidate, const auto & registered) {
          ++admissions;
          return rpp::CallbackResult{registered.empty() &&
          candidate.get_context().template get_parameter<float>("float_var") == 6.0f,
          "Unexpected constructed child"};
        };
      auto runtime = [&] {
          Builder builder(*NativePluginTest::data_manager, rpp::ClockOptions{}, true, validators);
          return builder.build_component(
            {NativePluginTest::test_data_dir + "/test_component_cpp", ""});
        }(); // All subsequent operations happen after the builder has been destroyed.
      EXPECT_EQ(admissions, 1);
      const auto initial = runtime.get_subcomponent_statuses("ctl1");
      ASSERT_EQ(initial.size(), 1u);
      EXPECT_EQ(initial.front().state, rpp::LifecycleState::UNCONFIGURED);
      ASSERT_TRUE(runtime.configure().success);
      const auto result = runtime.reload_component("ctl1", "subcomponent1");
      ASSERT_TRUE(result.success) << result.message;
      EXPECT_EQ(admissions, 2);
      const auto reloaded = runtime.get_subcomponent_statuses("ctl1");
      ASSERT_EQ(reloaded.size(), 1u);
      EXPECT_NE(reloaded.front().instance_id, initial.front().instance_id);
      EXPECT_EQ(reloaded.front().state, rpp::LifecycleState::INACTIVE);
      EXPECT_EQ(rpp::ComponentRuntimeAccess::registered_component(runtime, "ctl1",
      "subcomponent1").get_context().template get_parameter<float>("float_var"), 6.0f);
      EXPECT_TRUE(runtime.close().success);
    };
  check(rpp::SingleThreaded{});
  check(rpp::Concurrent{});
}

TEST_F(NativePluginTest, TestComplexInstancePluginUsingRuntimeBuilder)
{
    std::string component_folder = NativePluginTest::test_data_dir + "/test_component_cpp";
    bool validated = false;
    rpp::ComponentRuntimeBuilder::RegistrationValidators validators{
    {"rpp_testing::MotionController2D",
      {{"subcomponent1",
        [&validated](const rpp::ComponentRuntime & candidate, const auto & registered) {
          validated = true;
          return rpp::CallbackResult{registered.empty() &&
            candidate.get_context().get_parameter<float>("float_var") == 6.0f,
            "Unexpected initial candidate"};
        }}}}
    };

    auto context = rpp::ComponentRuntimeBuilder(
        *NativePluginTest::data_manager,
    [](const std::string & name, const rpp::ComponentSlot & type) {
      return name == "ctl1" && type.plugin_type == "rpp_testing::MotionController2D";
        }, rpp::ClockOptions{}, std::move(validators))
    .build_component({component_folder, ""});
    ASSERT_TRUE(validated);
    ASSERT_FALSE(context.allows_dynamic_components());
    ASSERT_TRUE(context.allows_dynamic_components("ctl1"));

    auto subcomponent_list = context.get_context().list_subcomponents();
    ASSERT_EQ(subcomponent_list.size(), 1);
    ASSERT_EQ(subcomponent_list[0], "ctl1");

    const auto & controller_context = context.get_context().get_subcomponent_context("ctl1");
    auto subcomponent = controller_context.get_instance<rpp_testing::MotionController2D>();

    auto odom_msg = rpp_testing::MotionController2D::Odometry2D();
    odom_msg.pose().position().x() = 1.0;
    odom_msg.pose().position().y() = 2.0;
    odom_msg.pose().yaw() = 1.57;
    auto result = subcomponent->step(odom_msg, 0.1);
    ASSERT_DOUBLE_EQ(result.x(), 3.0);
    ASSERT_DOUBLE_EQ(result.y(), 1.0);


    // TEST DEFAULT PARAMETERS LOADED FROM JSON FILE
    ASSERT_EQ(context.get_context().get_parameter<int>("int_var"), 1);
    ASSERT_EQ(context.get_context().get_parameter<std::string>("str_var"), "test");
    auto struct1 = context.get_context().get_parameter<TestStruct1>("struct1_var");
    ASSERT_EQ(struct1.width, 640);
    ASSERT_EQ(struct1.height, "480");
    ASSERT_DOUBLE_EQ(struct1.fps, 30.0);

    // TEST PARAMETERS OVERRIDDEN BY PYTHON MODULE
    ASSERT_FLOAT_EQ(context.get_context().get_parameter<float>("float_var"), 10.0f);
    auto struct2 = context.get_context().get_parameter<TestStruct2>("struct2_var");
    ASSERT_EQ(struct2.struct1.width, 800);
    ASSERT_EQ(struct2.struct1.height, "500");
    ASSERT_DOUBLE_EQ(struct2.struct1.fps, 35.0);
    ASSERT_EQ(struct2.values.size(), 5);
    ASSERT_EQ(struct2.values[0], 1);
    ASSERT_EQ(struct2.values[1], 2);
    ASSERT_EQ(struct2.values[2], 3);
    ASSERT_EQ(struct2.values[3], 4);
    ASSERT_EQ(struct2.values[4], 5);

    const auto & subcomponent_context = rpp::ComponentRuntimeAccess::registered_component(context,
    "ctl1", "subcomponent1");
    ASSERT_TRUE(subcomponent_context.allows_dynamic_components());
    ASSERT_EQ(subcomponent_context.get_context().list_subcomponents().size(), 0);
    // TEST PARAMETERS OF SUBCOMPONENT DEFAULT
    ASSERT_EQ(subcomponent_context.get_context().get_parameter<float>("float_var"), 6.0f);
    struct2 = subcomponent_context.get_context().get_parameter<TestStruct2>("struct2_var");
    ASSERT_EQ(struct2.struct1.width, 641);
    ASSERT_EQ(struct2.struct1.height, "481");
    ASSERT_DOUBLE_EQ(struct2.struct1.fps, 31.0);
    ASSERT_EQ(struct2.values.size(), 3);
    ASSERT_EQ(struct2.values[0], 2);
    ASSERT_EQ(struct2.values[1], 3);
    ASSERT_EQ(struct2.values[2], 4);

    // TEST PARAMETERS OF SUBCOMPONENT OVERRIDDEN BY PYTHON MODULE
    ASSERT_EQ(subcomponent_context.get_context().get_parameter<int>("int_var"), 10);
    ASSERT_EQ(subcomponent_context.get_context().get_parameter<std::string>("str_var"), "test10");
    struct1 = subcomponent_context.get_context().get_parameter<TestStruct1>("struct1_var");
    ASSERT_EQ(struct1.width, 800);
    ASSERT_EQ(struct1.height, "500");
    ASSERT_DOUBLE_EQ(struct1.fps, 35.0);
}


TEST_F(PythonAdapterTest, TestComponentCppWithPythonSubc) {

    std::string component_folder = NativePluginTest::test_data_dir +
    "/test_component_cpp_with_python_subc";

    auto context = rpp::ComponentRuntimeBuilder(
        *NativePluginTest::data_manager)
    .build_component({component_folder, ""});

    context.configure().require_success("on_configure");

    // The Python host owns the child's descendants. The local proxy exposes no fake local slots.
    const auto subcomponent_runtimes =
    rpp::ComponentRuntimeAccess::registered_components(context, "ctl_1");
    ASSERT_EQ(subcomponent_runtimes.size(), 1u);
    EXPECT_TRUE(subcomponent_runtimes.front()->get_context().list_subcomponents().empty());
    EXPECT_FALSE(context.get_context().is_native_subcomponent("ctl_1"));

    const auto & python_context = context.get_context().get_subcomponent_context("ctl_1");
    auto python_subcomponent = python_context.get_instance<rpp_testing::MotionController2D>();
    auto odom_msg = rpp_testing::MotionController2D::Odometry2D();
    odom_msg.pose().position().x() = 1.0;
    odom_msg.pose().position().y() = 2.0;
    odom_msg.pose().yaw() = 1.57;

    // The Python component rejects this state.
    ASSERT_FALSE(python_subcomponent->validate(odom_msg));

    odom_msg.pose().position().x() = 6.0;
    // Python accepts it, but its C++ child rejects it at the higher threshold.
    ASSERT_FALSE(python_subcomponent->validate(odom_msg));

    odom_msg.pose().position().x() = 11.0;
    // Both the Python component and the C++ child now accept it.
    ASSERT_TRUE(python_subcomponent->validate(odom_msg));
}


int main(int argc, char **argv)
{
  ::testing::InitGoogleTest(&argc, argv);

  setenv("RPP_HOME", AUTOGEN_RPP_HOME, 1);
  setenv("TEST_DATA_DIR", TEST_DATA_DIR, 1);

    // Pokrećemo GoogleTest najnormalnije
  return RUN_ALL_TESTS();
}
