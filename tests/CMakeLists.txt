add_executable(cxx_execute_tests test.cpp)
target_link_libraries(cxx_execute_tests cxx_execute_lib GTest::GTest GTest::Main)
gtest_discover_tests(cxx_execute_tests)
