cmake_minimum_required(VERSION 3.20)
project(cxx_execute VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(ENABLE_TESTS "Build and run tests" ON)
option(ENABLE_LIBRARY_MATRIX "Register the optional real-library module matrix" OFF)
set(CXX_EXECUTE_LIBRARY_MATRIX_ARGS "" CACHE STRING
  "Semicolon-separated arguments for the real-library matrix")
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
  src/ast_prefix.cpp src/clang_ast.cpp src/macro_extract.cpp src/module_facade.cpp src/project_inspect.cpp src/make_module.cpp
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
install(FILES
  docs/architecture.md
  docs/cache.md
  docs/configuration.md
  docs/module-discovery.md
  docs/module-generation.md
  docs/module-compatibility.md
  docs/real-library-testing.md
  DESTINATION ${CMAKE_INSTALL_DOCDIR}/docs)
install(FILES
  benchmarks/RESULTS.md
  benchmarks/ast-pch-results.json
  benchmarks/discovery-compare-results.json
  benchmarks/discovery-results.json
  benchmarks/flags-results.json
  benchmarks/goal1-after.json
  benchmarks/goal1-before.json
  benchmarks/goal2-results.json
  benchmarks/goal3-results.json
  benchmarks/results.json
  benchmarks/scripting-results-modgen-baseline.json
  benchmarks/scripting-results-step6.json
  benchmarks/scripting-results.json
  DESTINATION ${CMAKE_INSTALL_DOCDIR}/benchmarks)
install(FILES tests/validation.json DESTINATION ${CMAKE_INSTALL_DOCDIR}/tests)
install(FILES third_party/picosha2/LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR}/third_party/picosha2)

if(ENABLE_TESTS)
  enable_testing()

  function(add_isolated_test name)
    add_test(NAME ${name} COMMAND /bin/sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/run-isolated.sh" "${name}" ${ARGN})
  endfunction()

  add_executable(unit_tests tests/unit.cpp)
  target_link_libraries(unit_tests PRIVATE cxx_execute_lib)
  target_include_directories(unit_tests PRIVATE src)
  add_isolated_test(unit $<TARGET_FILE:unit_tests>)

  add_executable(scan_tests tests/scan_test.cpp)
  target_link_libraries(scan_tests PRIVATE cxx_execute_lib)
  target_include_directories(scan_tests PRIVATE src)
  add_isolated_test(scan $<TARGET_FILE:scan_tests>)

  add_executable(modgen_tests tests/modgen_test.cpp)
  target_link_libraries(modgen_tests PRIVATE cxx_execute_lib)
  target_include_directories(modgen_tests PRIVATE src)
  add_isolated_test(modgen $<TARGET_FILE:modgen_tests>)

  add_executable(process_tests tests/process_test.cpp)
  target_link_libraries(process_tests PRIVATE cxx_execute_lib)
  add_isolated_test(process $<TARGET_FILE:process_tests>)
  set_tests_properties(unit scan modgen process PROPERTIES TIMEOUT 120)

  function(add_script_test name timeout)
    add_isolated_test(${name}
      $<TARGET_FILE:cxx_execute> --compiler "${CMAKE_CXX_COMPILER}"
      --no-pch --workspace .
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/${name}.cpp" ${ARGN})
    set_tests_properties(${name} PROPERTIES TIMEOUT ${timeout})
  endfunction()

  add_script_test(integration 600 $<TARGET_FILE:cxx_execute>)
  add_script_test(config_integration 600 $<TARGET_FILE:cxx_execute>)
  add_script_test(scan_integration 600 $<TARGET_FILE:cxx_execute>)
  add_script_test(build_integration 900 $<TARGET_FILE:cxx_execute>)
  add_isolated_test(std_toolchain_integration /bin/sh
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/std_toolchain_integration.sh"
    $<TARGET_FILE:cxx_execute> "${CMAKE_CXX_COMPILER}")
  set_tests_properties(std_toolchain_integration PROPERTIES TIMEOUT 240)
  add_script_test(module_discovery_integration 900 $<TARGET_FILE:cxx_execute>)
  add_script_test(module_real_libraries 1800
    $<TARGET_FILE:cxx_execute> $<TARGET_FILE:cxx_make_module>)
  add_script_test(make_module_integration 900 $<TARGET_FILE:cxx_make_module>)
  if(ENABLE_LIBRARY_MATRIX)
    add_isolated_test(library_module_matrix $<TARGET_FILE:cxx_execute>
      --compiler "${CMAKE_CXX_COMPILER}" --no-pch --workspace .
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/library_matrix/run.cpp"
      $<TARGET_FILE:cxx_execute> $<TARGET_FILE:cxx_make_module>
      --compiler "${CMAKE_CXX_COMPILER}"
      --output "${CMAKE_CURRENT_BINARY_DIR}/library-module-matrix"
      ${CXX_EXECUTE_LIBRARY_MATRIX_ARGS})
    set_tests_properties(library_module_matrix PROPERTIES
      LABELS "real-libraries" RUN_SERIAL TRUE TIMEOUT 7200)
  endif()
endif()
