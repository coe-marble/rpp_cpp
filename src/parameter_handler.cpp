#include "rpp_cpp/parameter_handler.hpp"
#include <vector>
#include <utility>
#include <type_traits>
#include <pybind11/embed.h>

namespace rpp::params
{

ParameterHandler::ParameterHandler(const std::string & component_path, Parameters parameter_context)
: component_path_(component_path), parameter_context_(std::move(parameter_context))
{
  rpp::ensure_python_interpreter();
}

ParameterHandler::~ParameterHandler() = default;


void ParameterHandler::resolve_params(
  const ParametersDescription & description,
  const std::map<std::string, ParameterValue> & instance,
  std::unique_ptr<Parameters> & out_params)
{
  std::map<std::string, ParameterValue> resolved_params;

  for (const auto & param_desc : description) {
    auto it = instance.find(param_desc.name);
    if (it != instance.end()) {
      resolved_params[param_desc.name] = it->second;
    } else {
      resolved_params[param_desc.name] = param_desc.defaultValue;
    }
  }
  out_params.reset(new Parameters(resolved_params));
}

void ParameterHandler::resolve_params(
  const std::map<std::string, ParameterValue> & description,
  const std::map<std::string, ParameterValue> & instance,
  std::unique_ptr<Parameters> & out_params)
{
  std::map<std::string, ParameterValue> resolved_params;

  for (const auto & [param_name, param_desc] : description) {
    auto it = instance.find(param_name);
    if (it != instance.end()) {
      resolved_params[param_name] = it->second;
    } else {
      resolved_params[param_name] = param_desc;
    }
  }

  out_params.reset(new Parameters(resolved_params));
}

std::map<std::string, ParameterValue>
ParameterHandler::load_parameters_from_python_module()
{
  pybind11::gil_scoped_acquire gil;
  const auto helpers = pybind11::module_::import("rpp_common.parameter_helpers");
  pybind11::dict context;
  for (const auto & [name, value] : parameter_context_.as_map()) {
    context[pybind11::str(name)] = parameter_to_python(value);
  }
  auto parameters = helpers.attr("load_component_parameters")(component_path_, context);
  pybind11::dict target_dict = get_python_object_as_dict(parameters);

  std::map<std::string, ParameterValue> parameters_map;
  for (auto item : target_dict) {
    std::string key = item.first.cast<std::string>();
    if (key.rfind("__", 0) == 0) {
      continue;       // Skip private attributes
    }
    parameters_map[key] = parse_parameter_from_python(item.second);
  }
  return parameters_map;
}

pybind11::object ParameterHandler::parameter_to_python(const ParameterValue & value)
{
  return std::visit([](const auto & stored) -> pybind11::object {
             using Value = std::decay_t<decltype(stored)>;
             if constexpr (std::is_same_v<Value, std::nullptr_t>) {
               return pybind11::none();
             } else if constexpr (std::is_same_v<Value, ParameterValue::Array>) {
               pybind11::list result;
               for (const auto & element : stored) {
                 result.append(parameter_to_python(element));
               }
               return result;
             } else if constexpr (std::is_same_v<Value, ParameterValue::Object>) {
               pybind11::dict result;
               for (const auto & [name, element] : stored) {
                 result[pybind11::str(name)] = parameter_to_python(element);
               }
               return result;
             } else {
               return pybind11::cast(stored);
             }
  }, value.value);
}

pybind11::dict
ParameterHandler::get_python_object_as_dict(pybind11::handle obj)
{
  if (pybind11::isinstance<pybind11::dict>(obj)) {
    return pybind11::reinterpret_borrow<pybind11::dict>(obj);
  }

  bool is_dataclass = pybind11::hasattr(obj, "__dataclass_fields__");
  pybind11::dict target_dict;
  if (is_dataclass) {
    pybind11::module_ dataclasses_mod = pybind11::module_::import("dataclasses");
    return dataclasses_mod.attr("asdict")(obj).cast<pybind11::dict>();
  } else {
    return obj.attr("__dict__").cast<pybind11::dict>();
  }
}

ParameterValue
ParameterHandler::parse_parameter_from_python(pybind11::handle value)
{
  if (pybind11::isinstance<pybind11::bool_>(value)) {
    return ParameterValue(value.cast<bool>());
  } else if (pybind11::isinstance<pybind11::int_>(value)) {
    return ParameterValue(value.cast<int64_t>());
  } else if (pybind11::isinstance<pybind11::float_>(value)) {
    return ParameterValue(value.cast<double>());
  } else if (pybind11::isinstance<pybind11::str>(value)) {
    return ParameterValue(value.cast<std::string>());
  } else if (pybind11::isinstance<pybind11::list>(value)) {
    std::vector<ParameterValue> vec;
    for (const auto & elem : value) {
      vec.push_back(parse_parameter_from_python(elem));
    }
    return ParameterValue(vec);
  }
  auto target_dict = get_python_object_as_dict(value);

  std::map<std::string, ParameterValue> map;
  for (auto item : target_dict) {
    std::string key = item.first.cast<std::string>();
    if (key.rfind("__", 0) == 0) {
      continue;       // Skip private attributes
    }
    map[key] = parse_parameter_from_python(item.second);
  }
  return ParameterValue(map);
}
} // namespace rpp::params
