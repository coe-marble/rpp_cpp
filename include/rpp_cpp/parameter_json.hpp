#pragma once

#include "parameters.hpp"
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace rpp::params
{
inline ParameterValue parameter_value_from_json(const nlohmann::json & value)
{
  if (value.is_null()) {return {};}
  if (value.is_boolean()) {return value.get<bool>();}
  if (value.is_number_unsigned()) {
    const auto number = value.get<std::uint64_t>();
    if (number > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      throw std::invalid_argument("Parameter integer exceeds Int64");
    }
    return static_cast<std::int64_t>(number);
  }
  if (value.is_number_integer()) {return value.get<std::int64_t>();}
  if (value.is_number_float()) {
    const auto number = value.get<double>();
    if (!std::isfinite(number)) {throw std::invalid_argument("JSON parameters must be finite");}
    return number;
  }
  if (value.is_string()) {return value.get<std::string>();}
  if (value.is_array()) {
    ParameterValue::Array result;
    result.reserve(value.size());
    for (const auto & element : value) {
      result.push_back(parameter_value_from_json(element));
    }
    return result;
  }
  if (!value.is_object()) {throw std::invalid_argument("Unsupported JSON parameter type");}
  ParameterValue::Object result;
  for (const auto & element : value.items()) {
    result.emplace(element.key(), parameter_value_from_json(element.value()));
  }
  return result;
}

inline nlohmann::json parameter_value_to_json(const ParameterValue & value)
{
  return std::visit([](const auto & stored) -> nlohmann::json {
             using Value = std::decay_t<decltype(stored)>;
             if constexpr (std::is_same_v<Value, ParameterValue::Array>) {
               auto result = nlohmann::json::array();
               for (const auto & element : stored) {
                 result.push_back(parameter_value_to_json(element));
               }
               return result;
             } else if constexpr (std::is_same_v<Value, ParameterValue::Object>) {
               auto result = nlohmann::json::object();
               for (const auto & [name, element] : stored) {
                 result[name] = parameter_value_to_json(element);
               }
               return result;
             } else {
               if constexpr (std::is_same_v<Value, double>) {
                 if (!std::isfinite(stored)) {
                   throw std::invalid_argument("JSON parameters must be finite");
                 }
               }
               return stored;
             }
  }, value.value);
}

// JSON belongs at file and process boundaries. Runtime callers use Parameters.
inline Parameters parameters_from_json(const nlohmann::json & values)
{
  if (!values.is_object()) {throw std::invalid_argument("Parameters must be a JSON object");}
  auto parsed = parameter_value_from_json(values);
  return Parameters(std::get<ParameterValue::Object>(std::move(parsed.value)));
}

inline nlohmann::json parameters_to_json(const Parameters & parameters)
{
  auto result = nlohmann::json::object();
  for (const auto & [name, value] : parameters.as_map()) {
    result[name] = parameter_value_to_json(value);
  }
  return result;
}
}  // namespace rpp::params
