find_package(Threads REQUIRED)

include(GoogleTest)
add_executable(web_child_tests WebChildTest.cpp)
# The tests read sections with config_section, quieten the watcher's log through logger, and run /bin/sh and
# /bin/sleep as the child.
target_link_libraries(web_child_tests PRIVATE web_child config_section logger Threads::Threads GTest::gtest_main)
gtest_discover_tests(web_child_tests)
