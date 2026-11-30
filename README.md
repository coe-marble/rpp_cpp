# rpp_cpp

Script configurations may include a `ParameterContext` dictionary. Parameter
files resolve names with `rpp_common.parameter_helpers.append_namespace()`;
plugins borrow a shared, read-only `params::Parameters` dictionary through
`context.get_parameter_context()`, using `get<T>("key")` for typed access.
`ScriptRequest::namespace_name` can override its `namespace` entry for one run.

Documentation in `rpp_docs`:

- [C++ runtime](https://github.com/coe-marble/rpp_docs/blob/develop/docs/cpp-runtime.md).
- [Construction and ownership](https://github.com/coe-marble/rpp_docs/blob/develop/docs/cpp-context-flow.md).
- [Managed lifecycle](https://github.com/coe-marble/rpp_docs/blob/develop/docs/runtime-lifecycle.md).
