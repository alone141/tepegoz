find_package(Threads REQUIRED)

include(GoogleTest)
add_executable(broker_status_tests BrokerStatusTest.cpp)
# The tests publish from a stand-in broker, a ZeroMQ PUB socket of their own, and run the real broker of
# network_manager, with its log quietened through logger, to read what it writes.
target_link_libraries(broker_status_tests
    PRIVATE broker_status network_manager logger cppzmq-static Threads::Threads GTest::gtest_main)
gtest_discover_tests(broker_status_tests)
