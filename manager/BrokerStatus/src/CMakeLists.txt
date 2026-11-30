find_package(Threads REQUIRED)

add_library(broker_status STATIC BrokerStatus.cpp)
target_include_directories(broker_status PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
# The header names no ZeroMQ or configuration type. Private: reading the JSON with config_section, the socket, and
# the follower's thread.
target_link_libraries(broker_status PRIVATE config_section cppzmq-static Threads::Threads)
