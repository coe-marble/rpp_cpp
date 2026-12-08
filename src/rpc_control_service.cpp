#include "rpp_cpp/rpc_control_service.hpp"

namespace rpp
{

namespace detail
{
using WireParameter = runtime::ParameterValue;
using WireEntries = capnp::List<runtime::ParameterEntry>;
using Value = params::ParameterValue;

void write_parameter(WireParameter::Builder output, const Value & value);
Value read_parameter(WireParameter::Reader input);

void write_parameters(WireEntries::Builder output, const Value::Object & values)
{
  unsigned int index = 0;
  for (const auto & [name, value] : values) {
    auto entry = output[index++];
    entry.setName(name);
    write_parameter(entry.initValue(), value);
  }
}

void write_parameter(WireParameter::Builder output, const Value & value)
{
  std::visit([&](const auto & stored) {
      using Stored = std::decay_t<decltype(stored)>;
      if constexpr (std::is_same_v<Stored, std::nullptr_t>) {
        output.setNull();
      } else if constexpr (std::is_same_v<Stored, bool>) {
        output.setBoolean(stored);
      } else if constexpr (std::is_same_v<Stored, int64_t>) {
        output.setInteger(stored);
      } else if constexpr (std::is_same_v<Stored, double>) {
        output.setFloatingPoint(stored);
      } else if constexpr (std::is_same_v<Stored, std::string>) {
        output.setText(stored);
      } else if constexpr (std::is_same_v<Stored, Value::Array>) {
        auto items = output.initArray(stored.size());
        for (std::size_t index = 0; index < stored.size(); ++index) {
          write_parameter(items[index], stored[index]);
        }
      } else {
        write_parameters(output.initObject(stored.size()), stored);
      }
    }, value.value);
}

Value::Object read_parameters(WireEntries::Reader input)
{
  Value::Object values;
  for (const auto entry : input) {
    const auto name = entry.getName();
    if (!values.emplace(std::string(name.begin(), name.size()),
          read_parameter(entry.getValue())).second)
    {
      throw std::invalid_argument("Duplicate parameter name in RPC request");
    }
  }
  return values;
}

Value read_parameter(WireParameter::Reader input)
{
  switch (input.which()) {
    case WireParameter::NULL_: return {};
    case WireParameter::BOOLEAN: return input.getBoolean();
    case WireParameter::INTEGER: return input.getInteger();
    case WireParameter::FLOATING_POINT: return input.getFloatingPoint();
    case WireParameter::TEXT: {
        const auto text = input.getText();
        return std::string(text.begin(), text.size());
      }
    case WireParameter::ARRAY: {
        Value::Array items;
        for (const auto element : input.getArray()) {
          items.push_back(read_parameter(element));
        }
        return items;
      }
    case WireParameter::OBJECT: return read_parameters(input.getObject());
  }
  throw std::invalid_argument("Unknown parameter value type");
}
}  // namespace detail

::kj::Promise<void> RpcControlService::overrideParameters(OverrideParametersContext context)
{
  auto result = invoke([&] {
        const auto request = context.getParams();
        Instance instance;
        std::set<std::string> seen;
        auto resolved = resolve_instance(request.getInstanceId().cStr(), seen, instance, {});
        if (!resolved.success) {return resolved;}
        if (!instance.control->override_parameters) {
          return CallbackResult::failure("Hosted slot does not support parameter overrides");
        }
        const params::Parameters overrides(detail::read_parameters(request.getOverrides()));
        params::Parameters applied;
        auto accepted = instance.control->override_parameters(instance.id, overrides, applied);
        if (accepted.success) {
          detail::write_parameters(
          context.getResults().initParameters(applied.as_map().size()), applied.as_map());
        }
        return accepted;
    });
  write_result(context.getResults().initResult(), result);
  return ::kj::READY_NOW;
}

CallbackResult RpcControlClient::override_parameters(
  const std::string & connection_name, const params::Parameters & overrides,
  params::Parameters * applied)
{
  return override_instance_parameters(component_id(connection_name), overrides, applied);
}

CallbackResult RpcControlClient::override_instance_parameters(
  const std::string & instance_id, const params::Parameters & overrides,
  params::Parameters * applied)
{
  auto request = backend_.overrideParametersRequest();
  request.setInstanceId(instance_id);
  detail::write_parameters(request.initOverrides(overrides.as_map().size()), overrides.as_map());
  auto response = request.send().wait(io_context_.waitScope);
  const auto result = response.getResult();
  if (result.getSuccess() && applied) {
    *applied = params::Parameters(detail::read_parameters(response.getParameters()));
  }
  return {result.getSuccess(), result.getMessage().cStr()};
}

}  // namespace rpp
