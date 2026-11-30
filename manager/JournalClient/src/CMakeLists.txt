add_library(journal_client STATIC JournalClient.cpp)
target_include_directories(journal_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
# The request and the members a caller passes and gets are the structs of JournalServer.hpp, so the protocol has one
# definition. They are header-only, so the journal_server library is not needed; a caller includes the header.
target_include_directories(journal_client PUBLIC $<TARGET_PROPERTY:journal_server,INTERFACE_INCLUDE_DIRECTORIES>)
# The header names no ZeroMQ or configuration type. Private: reading journalctl's JSON, and the socket.
target_link_libraries(journal_client PRIVATE config_section cppzmq-static)
