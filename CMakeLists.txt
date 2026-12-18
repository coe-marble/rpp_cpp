cmake_minimum_required(VERSION 3.12)
project(rpp_cpp)

if(CMAKE_COMPILER_IS_GNUCXX OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

if(NOT CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 17)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# find dependencies
find_package(ament_cmake QUIET)
find_package(CapnProto 1.1.0 EXACT REQUIRED)
find_package(nlohmann_json REQUIRED)
find_package(pybind11 REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Development)
find_package(rclcpp QUIET)
# uncomment the following section in order to fill in
# further dependencies manually.
# find_package(<dependency> REQUIRED)

if(rclcpp_FOUND)
    message(STATUS "--> ROS 2 environment DETECTED. Using rclcpp logging backend.")
else()
    message(STATUS "--> ROS 2 NOT detected. Falling back to spdlog backend.")
    # Search for system-wide spdlog (installed via apt, vcpkg, conan, etc.)
    find_package(spdlog REQUIRED)
endif()

# ---------------------------------------------------------------------------
# STEP 1: CONFIGURE/BUILD CORE C++ TARGETS
# ---------------------------------------------------------------------------

add_library(rpp_cpp_core SHARED
  src/logger.cpp
  src/clock.cpp
)
target_include_directories(rpp_cpp_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
if(rclcpp_FOUND)
    target_compile_definitions(rpp_cpp_core PUBLIC RPP_USE_ROS2_LOGGING)
    target_link_libraries(rpp_cpp_core PUBLIC rclcpp::rclcpp)
else()
    target_compile_definitions(rpp_cpp_core PUBLIC RPP_USE_SPDLOG_LOGGING)
    target_link_libraries(rpp_cpp_core PUBLIC spdlog::spdlog)
endif()


add_library(rpp_cpp SHARED
  src/capability_input.cpp
  src/context.cpp
  src/runtime.cpp
  src/component_runtime_builder.cpp
  src/slot_manager.cpp
  src/component_constructor.cpp
  src/plugin_runtime.capnp.c++
  src/rpc_data.cpp
  src/rpc_control_service.cpp
  src/data_manager.cpp
  src/data_model.cpp
  src/parameter_handler.cpp
  src/python_helpers.cpp
  src/rpp_paths.cpp
  src/plugin_loader.cpp
  src/child_process.cpp
)
target_link_libraries(rpp_cpp
PUBLIC
  rpp_cpp_core
  CapnProto::capnp
  CapnProto::capnp-rpc
  nlohmann_json::nlohmann_json
PRIVATE
  ${CMAKE_DL_LIBS}
  Python3::Python
  pybind11::embed
)
target_link_options(rpp_cpp PUBLIC "-rdynamic")

if(WIN32)
  target_link_libraries(rpp_cpp PRIVATE ws2_32)
endif()

set_target_properties(rpp_cpp PROPERTIES
  POSITION_INDEPENDENT_CODE TRUE
)
target_include_directories(rpp_cpp
PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include/rpp_cpp
)

add_executable(component_server_cpp src/component_server.cpp)
target_include_directories(component_server_cpp PRIVATE include)
target_link_libraries(component_server_cpp rpp_cpp)

install(TARGETS component_server_cpp
  DESTINATION lib/${PROJECT_NAME}
)

install(DIRECTORY include/
  DESTINATION include
)
install(DIRECTORY DESTINATION bin)
install(CODE "
  execute_process(
    COMMAND \${CMAKE_COMMAND} -E create_symlink
    \"../lib/${PROJECT_NAME}/component_server_cpp\"
    \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/rpp_component_server_cpp\"
)
")

install(TARGETS rpp_cpp rpp_cpp_core
  EXPORT export_rpp_cpp
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

if(ament_cmake_FOUND)
  ament_export_targets(export_rpp_cpp HAS_LIBRARY_TARGET)
  ament_export_include_directories(include)
  if(rclcpp_FOUND)
      ament_export_dependencies(CapnProto nlohmann_json rclcpp)
  else()
      ament_export_dependencies(CapnProto nlohmann_json spdlog)
  endif()
endif()

# Write the runtime path only when the RPP CLI is available. This keeps a
# standalone CMake build independent from the Python tooling.
# A reused build directory can still point to a CLI from an older environment.
if(RPP_CLI_EXECUTABLE AND NOT EXISTS "${RPP_CLI_EXECUTABLE}")
  unset(RPP_CLI_EXECUTABLE CACHE)
endif()
find_program(RPP_CLI_EXECUTABLE rpp)
if(RPP_CLI_EXECUTABLE)
  add_custom_target(write_rpp_cpp_core_path ALL
    COMMAND ${RPP_CLI_EXECUTABLE} registry config set RPP_CPP_CORE_PATH "${CMAKE_CURRENT_BINARY_DIR}"
    COMMENT "Writing RPP_CPP_CORE_PATH to .rpp configuration file..."
  )
  add_dependencies(write_rpp_cpp_core_path rpp_cpp)
else()
  message(STATUS "rpp CLI not found; skipping RPP_CPP_CORE_PATH configuration.")
endif()

if(BUILD_TESTING AND ament_cmake_FOUND)

  find_package(ament_lint_auto REQUIRED)
  find_package(ament_cmake_gtest REQUIRED)

  # rpp_testing owns the precompiled fixture. It is prepared explicitly by
  # rpp_testing/scripts/build_rpp_autogen.sh and is never generated here.
  execute_process(
      COMMAND ${Python3_EXECUTABLE} -c
      "import os, rpp_testing; print(list(rpp_testing.__path__)[0])"
      OUTPUT_VARIABLE RPP_TESTING_PATH
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE RPP_TESTING_STATUS
      ERROR_VARIABLE PY_ERROR
  )

  if(NOT DEFINED RPP_TESTING_STATUS OR NOT RPP_TESTING_STATUS EQUAL 0)
      message(FATAL_ERROR
        "Could not find the rpp_testing package or there was an error while trying to import it.\n"
        "Please ensure that the rpp_testing package is installed and accessible in your Python environment.\n"
      )
  endif()
  set(GENERATED_DIR "${RPP_TESTING_PATH}/rpp_autogen")
  set(INCLUDE_GENERATED_DIR "${GENERATED_DIR}/.rpp/interfaces/cpp")
  if(NOT IS_DIRECTORY "${INCLUDE_GENERATED_DIR}")
    message(FATAL_ERROR
      "Missing precompiled RPP test fixture at '${GENERATED_DIR}'.\n"
      "Run rpp_testing/scripts/build_rpp_autogen.sh --local first.")
  endif()

  execute_process(
    COMMAND ${Python3_EXECUTABLE} -c
      "from pathlib import Path; import rpp_common; print(Path(next(iter(rpp_common.__path__))) / 'plugin_types')"
    OUTPUT_VARIABLE COMMON_PLUGIN_TYPES_DIR
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE COMMON_PLUGIN_TYPES_STATUS
  )
  if(NOT COMMON_PLUGIN_TYPES_STATUS EQUAL 0 OR NOT IS_DIRECTORY "${COMMON_PLUGIN_TYPES_DIR}")
    message(FATAL_ERROR "Could not find the rpp_common plugin-type schemas.")
  endif()

  # The precompiled fixture contains Cap'n Proto source generated from these
  # schemas. Test compilation uses those sources directly.
  set(rpp_common_SCHEMA_DIR "${COMMON_PLUGIN_TYPES_DIR}")
  set(rpp_testing_SCHEMA_DIR "${RPP_TESTING_PATH}/plugin_types")
  set(GENERATED_SOURCES)
  foreach(SCHEMA_LIBRARY IN ITEMS rpp_common rpp_testing)
    file(GLOB SCHEMAS CONFIGURE_DEPENDS "${${SCHEMA_LIBRARY}_SCHEMA_DIR}/*.capnp")
    if(NOT SCHEMAS)
      message(FATAL_ERROR "Could not find the bundled ${SCHEMA_LIBRARY} plugin-type schemas.")
    endif()
    foreach(SCHEMA IN LISTS SCHEMAS)
      get_filename_component(SCHEMA_NAME "${SCHEMA}" NAME)
      set(GENERATED_SOURCE "${INCLUDE_GENERATED_DIR}/capnp_gen/${SCHEMA_LIBRARY}/${SCHEMA_NAME}.c++")
      if(NOT EXISTS "${GENERATED_SOURCE}")
        message(FATAL_ERROR
          "Precompiled fixture is missing '${GENERATED_SOURCE}'. Regenerate rpp_testing/rpp_autogen.")
      endif()
      list(APPEND GENERATED_SOURCES "${GENERATED_SOURCE}")
    endforeach()
  endforeach()
  set(TEST_INTERFACE_HEADER "${INCLUDE_GENERATED_DIR}/rpp_plugin_types/rpp_testing/TestInterfaceAll.hpp")
  if(EXISTS "${TEST_INTERFACE_HEADER}")
    file(STRINGS "${TEST_INTERFACE_HEADER}" TEST_INTERFACE_RETURN REGEX "funcWithInterfaceReturn")
  endif()
  if(NOT TEST_INTERFACE_RETURN)
    message(FATAL_ERROR
      "The generated TestInterfaceAll fixture is missing its interface return. "
      "Regenerate rpp_testing/rpp_autogen with rpp_testing/scripts/build_rpp_autogen.sh.")
  endif()
  set(TEST_PYTHON_ADAPTER
    "${GENERATED_DIR}/.rpp/interfaces/python/rpp_plugin_types/rpp_testing/TestInterfaceAll_AdapterServer.py")
  if(NOT EXISTS "${TEST_PYTHON_ADAPTER}")
    message(FATAL_ERROR
      "The generated Python TestInterfaceAll adapter is missing. "
      "Regenerate rpp_testing/rpp_autogen with rpp_testing/scripts/build_rpp_autogen.sh.")
  endif()

  # ---------------------------------------------------------------------------
  # STEP 3: BUILD TEST TARGETS
  # ---------------------------------------------------------------------------

  ament_add_gtest(test_message_allocation tests/test_message_allocation.cpp)
  target_sources(test_message_allocation PRIVATE ${GENERATED_SOURCES})
  target_include_directories(test_message_allocation PRIVATE include ${INCLUDE_GENERATED_DIR})
  # The shared fixture includes RPC interfaces alongside the allocation structs.
  target_link_libraries(test_message_allocation CapnProto::capnp CapnProto::capnp-rpc)


  ament_add_gtest(test_instance_plugin_cpp tests/test_instance_plugin_cpp.cpp)
  target_sources(test_instance_plugin_cpp PRIVATE ${GENERATED_SOURCES})

  target_include_directories(test_instance_plugin_cpp PRIVATE include ${INCLUDE_GENERATED_DIR})
  target_compile_definitions(test_instance_plugin_cpp PRIVATE
    AUTOGEN_RPP_HOME="${GENERATED_DIR}/.rpp"
    TEST_DATA_DIR="${RPP_TESTING_PATH}/data"
  )
  target_link_libraries(test_instance_plugin_cpp rpp_cpp)

  set(CAPABILITY_SCHEMA "${INCLUDE_GENERATED_DIR}/capnp_gen/test_capability/capability.capnp.c++")
  set(CAPABILITY_HEADER
    "${INCLUDE_GENERATED_DIR}/rpp_plugin_types/test_capability/ValueReader_Capability.hpp")
  if(NOT EXISTS "${CAPABILITY_SCHEMA}" OR NOT EXISTS "${CAPABILITY_HEADER}")
    message(FATAL_ERROR
      "Missing generated capability fixture for test_capability. "
      "Regenerate rpp_testing/rpp_autogen with rpp_testing/scripts/build_rpp_autogen.sh.")
  endif()
  ament_add_gtest(test_rpc_data tests/test_rpc_data.cpp TIMEOUT 20 ENV RPP_RPC_BORROW_DATA=1)
  target_sources(test_rpc_data PRIVATE "${CAPABILITY_SCHEMA}")
  target_include_directories(test_rpc_data PRIVATE "${INCLUDE_GENERATED_DIR}")
  target_link_libraries(test_rpc_data rpp_cpp)

  ament_add_gtest(test_capability_input tests/test_capability_input.cpp TIMEOUT 20)
  target_sources(test_capability_input PRIVATE "${CAPABILITY_SCHEMA}" ${GENERATED_SOURCES})
  target_include_directories(test_capability_input PRIVATE include "${INCLUDE_GENERATED_DIR}")
  target_compile_definitions(test_capability_input PRIVATE
    AUTOGEN_RPP_HOME="${GENERATED_DIR}/.rpp"
    TEST_DATA_DIR="${RPP_TESTING_PATH}/data")
  target_link_libraries(test_capability_input rpp_cpp)

  ament_add_gtest(test_rpp_cpp tests/test_parameters.cpp)

  ament_add_gtest(test_callback_result tests/test_callback_result.cpp)
  target_include_directories(test_callback_result PRIVATE include)

  ament_add_gtest(test_lifecycle tests/test_lifecycle.cpp)
  target_include_directories(test_lifecycle PRIVATE include)

  ament_add_gtest(test_context_lifecycle tests/test_context_lifecycle.cpp)
  target_include_directories(test_context_lifecycle PRIVATE include)
  target_link_libraries(test_context_lifecycle rpp_cpp)

  ament_add_gtest(test_slot_manager tests/test_slot_manager.cpp)
  target_include_directories(test_slot_manager PRIVATE include)
  target_link_libraries(test_slot_manager rpp_cpp)

  add_library(rpp_cpp_test_plugins SHARED tests/support/script_builder_plugin.cpp)
  target_include_directories(rpp_cpp_test_plugins PRIVATE include)
  target_link_libraries(rpp_cpp_test_plugins PRIVATE rpp_cpp)
  set_target_properties(rpp_cpp_test_plugins PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)

  ament_add_gtest(test_script_runtime_builder tests/test_script_runtime_builder.cpp)
  target_include_directories(test_script_runtime_builder PRIVATE include)
  target_link_libraries(test_script_runtime_builder rpp_cpp)
  target_compile_definitions(test_script_runtime_builder PRIVATE
    TEST_PLUGIN_LIBRARY="$<TARGET_FILE:rpp_cpp_test_plugins>"
  )
  add_dependencies(test_script_runtime_builder rpp_cpp_test_plugins)

  ament_add_gtest(test_component_runtime_scenarios tests/test_component_runtime_scenarios.cpp)
  target_include_directories(test_component_runtime_scenarios PRIVATE include)
  target_link_libraries(test_component_runtime_scenarios rpp_cpp)

  ament_add_gtest(test_rpc_control_service tests/test_rpc_control_service.cpp)
  target_include_directories(test_rpc_control_service PRIVATE include)
  target_link_libraries(test_rpc_control_service rpp_cpp)

  add_dependencies(test_rpp_cpp rpp_cpp)
  target_include_directories(test_rpp_cpp PRIVATE include
    ${Python3_INCLUDE_DIRS}
    ${pybind11_INCLUDE_DIRS})
  target_link_libraries(test_rpp_cpp rpp_cpp)
  target_compile_definitions(test_rpp_cpp PRIVATE
    TEST_DATA_DIR="${RPP_TESTING_PATH}/data"
  )

  # the following line skips the linter which checks for copyrights
  # comment the line when a copyright and license is added to all source files
  set(ament_cmake_copyright_FOUND TRUE)
  # the following line skips cpplint (only works in a git repo)
  # comment the line when this package is in a git repo and when
  # a copyright and license is added to all source files
  set(ament_cmake_cpplint_FOUND TRUE)
  # These checked-in files are generated by Cap'n Proto and must not be
  # reformatted.  ament_lint_auto passes this exclusion only to its file-based
  # linters; all other project files continue to be linted normally.
  set(AMENT_LINT_AUTO_FILE_EXCLUDE
    "include/rpp_cpp/plugin_runtime.capnp.h"
    "src/plugin_runtime.capnp.c++"
  )
  ament_lint_auto_find_test_dependencies()
elseif(BUILD_TESTING)
  message(WARNING "C++ tests require ament_cmake; skipping them in a standalone CMake build.")
endif()

if(ament_cmake_FOUND)
  ament_package()
endif()
