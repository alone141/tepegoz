find_package(Threads REQUIRED)

include(GoogleTest)
add_executable(journal_client_tests JournalClientTest.cpp)
# The tests ask a real journal server, run against stand-in journalctl and systemctl scripts, and a stand-in of their
# own: a ZeroMQ ROUTER that answers late or not at all.
target_link_libraries(journal_client_tests
    PRIVATE journal_client journal_server cppzmq-static Threads::Threads GTest::gtest_main)
gtest_discover_tests(journal_client_tests)
