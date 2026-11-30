#pragma once
#include <stdexcept>
#include <string_view>
#include <utility>
#include <string>
#include <map>
#include "parameter_description.hpp"

namespace rpp
{
class ComponentRuntimeAccess;
}

namespace rpp::params
{

class Parameters
{
  friend class ParameterHandler;
  friend class ::rpp::ComponentRuntimeAccess;

public:
  explicit Parameters(
    std::map<std::string, ParameterValue> values)
  : values_(std::move(values)) {}

  Parameters()
  : values_() {}

  /// Borrow the typed values for iteration or serialization without copying.
  const std::map<std::string, ParameterValue> & as_map() const
  {
    return values_;
  }

  template<typename T>
  T get(std::string_view name) const
  {
    if (!contains(name)) {
      throw std::runtime_error(
                "Parameter '" + std::string(name) +
                  "' not found.");
    }
    return ParameterConverter<T>::from(
            values_.at(std::string(name))
    );
  }


  bool contains(
    std::string_view name) const
  {
    return values_.find(std::string(name)) !=
           values_.end();
  }

private:
  std::map<std::string, ParameterValue> values_;
};
} // namespace rpp::params
