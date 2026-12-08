#include "fake_plugins.hpp"

extern "C" std::uint32_t rpp_cpp_plugin_abi_version()
{
  return rpp::cpp_plugin_abi_version;
}

extern "C" rpp::Plugin * create_plugin()
{
  return new rpp::testing::ScriptBuilderPlugin();
}
