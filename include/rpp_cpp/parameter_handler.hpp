#pragma once
#include <memory>
#include <string>
#include <map>
#include "parameters.hpp"
#include "python_helpers.hpp"

namespace rpp::params
{

class ParameterHandler
{
private:
  std::string component_path_;
  Parameters parameter_context_;

  pybind11::dict get_python_object_as_dict(pybind11::handle obj);
  ParameterValue parse_parameter_from_python(pybind11::handle value);
  static pybind11::object parameter_to_python(const ParameterValue & value);

public:
  ParameterHandler(
    const std::string & component_path,
    Parameters parameter_context = {});

  ~ParameterHandler();

  std::map<std::string, ParameterValue> load_parameters_from_python_module();

  static void resolve_params(
    const ParametersDescription & description,
    const std::map<std::string, ParameterValue> & instance,
    std::unique_ptr<Parameters> & out_params);

  static void resolve_params(
    const std::map<std::string, ParameterValue> & description,
    const std::map<std::string, ParameterValue> & instance,
    std::unique_ptr<Parameters> & out_params);
};


} // namespace rpp::params
