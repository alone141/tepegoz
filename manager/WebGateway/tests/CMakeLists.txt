find_package(Threads REQUIRED)

include(GoogleTest)
# One test file per area of the page, sharing the stand-ins of GatewayTestSupport: a report publisher and a broker
# on ZeroMQ sockets of their own. They ask the gateway as a browser would, with the client of the same HTTP library.
add_executable(web_gateway_tests
    GatewayTestSupport.cpp
    WebGatewayTest.cpp)
target_include_directories(web_gateway_tests
    PRIVATE
        $<TARGET_PROPERTY:Process,INTERFACE_INCLUDE_DIRECTORIES>
        $<TARGET_PROPERTY:Tepegoz,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(web_gateway_tests
    PRIVATE web_gateway status_table config_section cppzmq-static cpp_httplib Threads::Threads GTest::gtest_main)
gtest_discover_tests(web_gateway_tests)
