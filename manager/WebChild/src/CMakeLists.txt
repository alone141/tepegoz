find_package(Threads REQUIRED)

add_library(web_child STATIC WebChild.cpp)
target_include_directories(web_child PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
# The header only names ConfigSection; reading the section and logging are the implementation's.
target_link_libraries(web_child PRIVATE config_section logger Threads::Threads)
