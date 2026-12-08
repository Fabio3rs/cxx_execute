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
  src/util.cpp src/process.cpp src/config.cpp src/dependency.cpp
  src/cache.cpp src/compiler.cpp src/pch.cpp src/runner.cpp)
target_include_directories(cxx_execute_lib PUBLIC include PRIVATE
  third_party/picosha2 "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_options(cxx_execute_lib PRIVATE -Wall -Wextra -Wpedantic)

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
install(TARGETS cxx_execute RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES README.md DESTINATION ${CMAKE_INSTALL_DOCDIR})
install(FILES third_party/picosha2/LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR}/third_party/picosha2)

if(ENABLE_TESTS)
  enable_testing()

  add_executable(unit_tests tests/unit.cpp)
  target_link_libraries(unit_tests PRIVATE cxx_execute_lib)
  add_test(NAME unit COMMAND unit_tests)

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
endif()
