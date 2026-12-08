#include "rpp_cpp/data_manager.hpp"

#include <algorithm>

namespace rpp
{

ScriptRuntimeSettings RppDataManager::resolve_script_runtime_settings(
  const std::string & library, const std::string & script_name,
  const std::string & configuration_name, std::string namespace_name)
{
  if (library.empty() || script_name.empty()) {
    throw std::invalid_argument("Script library and name must be set.");
  }
  auto description_path = get_script_description_path_from_library(library, script_name);
  const auto description = load_script_description(description_path);
  auto configuration = configuration_name.empty() ?
    description.active_configuration : configuration_name;
  const auto context = description.get_parameter_context(configuration);
  auto runtime_name = description.runtime_name;
  if (runtime_name.empty()) {
    const auto qualifier = script_name.find("::");
    runtime_name = qualifier == std::string::npos ? script_name : script_name.substr(qualifier + 2);
  }
  const auto valid_first_character = [](char character) {
      return character == '_' || (character >= 'A' && character <= 'Z') ||
             (character >= 'a' && character <= 'z');
    };
  if (runtime_name.empty() || !valid_first_character(runtime_name.front()) ||
    !std::all_of(runtime_name.begin() + 1, runtime_name.end(), [&](char character) {
      return valid_first_character(character) || (character >= '0' && character <= '9');
      }))
  {
    throw std::invalid_argument("Invalid ROS runtime name '" + runtime_name + "'.");
  }
  if ((namespace_name.empty() || namespace_name == "/") && context.contains("namespace")) {
    namespace_name = context.get<std::string>("namespace");
  }
  if (namespace_name.empty() || namespace_name.front() != '/') {
    namespace_name.insert(0, 1, '/');
  }
  if (namespace_name.size() > 1 && namespace_name.back() == '/') {
    namespace_name.pop_back();
  }
  auto interface_prefix = (namespace_name == "/" ? "" : namespace_name) + "/" + runtime_name;
  return {std::move(description_path), std::move(configuration), std::move(namespace_name),
    std::move(interface_prefix)};
}

}  // namespace rpp
