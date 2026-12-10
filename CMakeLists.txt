cmake_minimum_required(VERSION 3.20)
project(cxx_execute VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(ENABLE_TESTS "Build and run tests" ON)
option(ENABLE_SANITIZERS "Enable address and undefined behavior sanitizers" OFF)
set(CXX_EXECUTE_SANITIZERS "" CACHE STRING
  "Explicit -fsanitize= list (e.g. thread); overrides ENABLE_SANITIZERS")

file(READ resources/default_pch.hpp DEFAULT_PCH)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS resources/default_pch.hpp)
configure_file(src/default_pch.hpp.in generated/default_pch.hpp @ONLY)

add_library(cxx_execute_lib STATIC
  src/util.cpp src/sha256.cpp src/execution.cpp src/process.cpp
  src/config.cpp src/config_ops.cpp src/dependency.cpp src/lookup.cpp
  src/metrics.cpp src/cache.cpp src/artifact_store.cpp src/flags.cpp src/toolchain.cpp src/pch.cpp
  src/runner.cpp src/build.cpp src/json.cpp src/scan.cpp src/graph.cpp src/scan_cli.cpp src/packages.cpp src/dpkg_index.cpp
  src/ast_prefix.cpp src/clang_ast.cpp src/module_facade.cpp src/project_inspect.cpp src/make_module.cpp
  src/module_manifest.cpp src/module_resolver.cpp src/modules_cli.cpp)
target_include_directories(cxx_execute_lib PUBLIC include PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_options(cxx_execute_lib PRIVATE -Wall -Wextra -Wpedantic)
# dlopen (libsqlite3 for the package index, loaded only by "packages").
target_link_libraries(cxx_execute_lib PUBLIC ${CMAKE_DL_LIBS})

set(sanitizers "${CXX_EXECUTE_SANITIZERS}")
if(sanitizers STREQUAL "" AND ENABLE_SANITIZERS)
  set(sanitizers "address,undefined")
endif()
if(NOT sanitizers STREQUAL "")
  target_compile_options(cxx_execute_lib PUBLIC -fsanitize=${sanitizers} -fno-omit-frame-pointer)
  target_link_options(cxx_execute_lib PUBLIC -fsanitize=${sanitizers})
endif()

add_executable(cxx_execute src/main.cpp)
target_link_libraries(cxx_execute PRIVATE cxx_execute_lib)

include(GNUInstallDirs)
# Experimental: named module facades for installed libraries (stage 1;
# the same implementation backs cxx_execute's "modules" commands).
add_executable(cxx_make_module src/make_module_main.cpp)
target_link_libraries(cxx_make_module PRIVATE cxx_execute_lib)
target_include_directories(cxx_make_module PRIVATE src)

install(TARGETS cxx_execute cxx_make_module RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES README.md LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR})
install(FILES docs/module-discovery.md DESTINATION ${CMAKE_INSTALL_DOCDIR}/docs)
install(FILES third_party/picosha2/LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR}/third_party/picosha2)

if(ENABLE_TESTS)
  enable_testing()

  add_executable(unit_tests tests/unit.cpp)
  target_link_libraries(unit_tests PRIVATE cxx_execute_lib)
  target_include_directories(unit_tests PRIVATE src)
  add_test(NAME unit COMMAND unit_tests)
  add_executable(scan_tests tests/scan_test.cpp)
  target_link_libraries(scan_tests PRIVATE cxx_execute_lib)
  target_include_directories(scan_tests PRIVATE src)
  add_test(NAME scan COMMAND scan_tests)

  add_executable(modgen_tests tests/modgen_test.cpp)
  target_link_libraries(modgen_tests PRIVATE cxx_execute_lib)
  target_include_directories(modgen_tests PRIVATE src)
  add_test(NAME modgen COMMAND modgen_tests)

  add_executable(process_tests tests/process_test.cpp)
  target_link_libraries(process_tests PRIVATE cxx_execute_lib)
  add_test(NAME process COMMAND process_tests)

  add_test(NAME integration COMMAND ${CMAKE_COMMAND} -E env
    "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-cache"
    "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-config"
    $<TARGET_FILE:cxx_execute> --compiler ${CMAKE_CXX_COMPILER} --no-pch
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration.cpp $<TARGET_FILE:cxx_execute>)
  set_tests_properties(integration PROPERTIES TIMEOUT 600
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME config_integration COMMAND ${CMAKE_COMMAND} -E env
    "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-cache"
    "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-config"
    $<TARGET_FILE:cxx_execute> --compiler ${CMAKE_CXX_COMPILER} --no-pch
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/config_integration.cpp $<TARGET_FILE:cxx_execute>)
  set_tests_properties(config_integration PROPERTIES TIMEOUT 600
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME scan_integration COMMAND ${CMAKE_COMMAND} -E env
    "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-cache"
    "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-config"
    $<TARGET_FILE:cxx_execute> --compiler ${CMAKE_CXX_COMPILER} --no-pch
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/scan_integration.cpp $<TARGET_FILE:cxx_execute>)
  set_tests_properties(scan_integration PROPERTIES TIMEOUT 600
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME build_integration COMMAND ${CMAKE_COMMAND} -E env
    "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-cache"
    "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-config"
    $<TARGET_FILE:cxx_execute> --compiler ${CMAKE_CXX_COMPILER} --no-pch
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/build_integration.cpp $<TARGET_FILE:cxx_execute>)
  set_tests_properties(build_integration PROPERTIES TIMEOUT 900
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME module_discovery_integration COMMAND ${CMAKE_COMMAND} -E env
    "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-cache"
    "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-config"
    $<TARGET_FILE:cxx_execute> --compiler ${CMAKE_CXX_COMPILER} --no-pch
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/module_discovery_integration.cpp
    $<TARGET_FILE:cxx_execute>)
  set_tests_properties(module_discovery_integration PROPERTIES TIMEOUT 900
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  # Real libraries: each case SKIPs unless its prefix is given (see
  # tools/real_library_prefixes.sh); the variables pass through.
  add_test(NAME module_real_libraries COMMAND ${CMAKE_COMMAND} -E env
    "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-cache"
    "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-config"
    $<TARGET_FILE:cxx_execute> --compiler ${CMAKE_CXX_COMPILER} --no-pch
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/module_real_libraries.cpp
    $<TARGET_FILE:cxx_execute> $<TARGET_FILE:cxx_make_module>)
  set_tests_properties(module_real_libraries PROPERTIES TIMEOUT 1800
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME make_module_integration COMMAND ${CMAKE_COMMAND} -E env
    "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-cache"
    "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/script-config"
    $<TARGET_FILE:cxx_execute> --compiler ${CMAKE_CXX_COMPILER} --no-pch
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/make_module_integration.cpp
    $<TARGET_FILE:cxx_make_module>)
  set_tests_properties(make_module_integration PROPERTIES TIMEOUT 900
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endif()
