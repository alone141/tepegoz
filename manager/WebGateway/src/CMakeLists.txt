# The page's files are compiled into the library, so the program needs nothing installed beside it. EmbedPage.cmake
# writes every file of the page folder into PageFiles.cpp as arrays of bytes, at build time and again whenever one
# of them changes. A file added to the folder is picked up when CMake runs again, which the glob makes happen.
# Göz's mark is the GUI's own goz.svg, so the page's icon cannot drift from it; it is served as /goz.svg.
set(page_dir ${CMAKE_CURRENT_SOURCE_DIR}/../page)
set(mark_path ${PROJECT_SOURCE_DIR}/../gui/goz.svg)
if(NOT EXISTS ${mark_path})
    message(FATAL_ERROR "${mark_path} is missing: the web page shows Göz's mark from the gui folder beside manager.")
endif()
file(GLOB page_paths CONFIGURE_DEPENDS ${page_dir}/*)
list(APPEND page_paths ${mark_path})
list(JOIN page_paths "|" page_path_list)
set(page_source ${CMAKE_CURRENT_BINARY_DIR}/PageFiles.cpp)
add_custom_command(
    OUTPUT ${page_source}
    COMMAND ${CMAKE_COMMAND} -DFILES=${page_path_list} -DOUTPUT=${page_source}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/EmbedPage.cmake
    DEPENDS ${page_paths} ${CMAKE_CURRENT_SOURCE_DIR}/EmbedPage.cmake
    COMMENT "Compiling the page's files into PageFiles.cpp"
    VERBATIM)

# One source file per area of the page (Areas.hpp), so areas can be written side by side. Only HttpServer.cpp
# includes httplib.h, which takes the compiler about 13 s and 0.6 GB; the others see the server through
# HttpServer.hpp, so the library can be replaced in that one file.
add_library(web_gateway STATIC
    WebGateway.cpp
    HttpServer.cpp
    EventStream.cpp
    ReportFeed.cpp
    ActionLog.cpp
    CommandSender.cpp
    StatusArea.cpp
    CommandArea.cpp
    ActivityArea.cpp
    ServiceHistory.cpp
    ServiceArea.cpp
    LogArea.cpp
    NetworkFeed.cpp
    NetworkArea.cpp
    LogRecorder.cpp
    RecordArea.cpp
    ${page_source})
target_include_directories(web_gateway PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
# The private headers, and PageFiles.hpp for the written PageFiles.cpp in the build folder.
target_include_directories(web_gateway PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# The command layout is a header-only struct of Tepegoz; its library is not needed.
target_include_directories(web_gateway PRIVATE $<TARGET_PROPERTY:Tepegoz,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(web_gateway
    PRIVATE status_client status_table service_registry journal_client cppzmq-static cpp_httplib Threads::Threads)
# The network manager's page follows the broker's status and events.
target_link_libraries(web_gateway PRIVATE broker_status)

# The service registry's area: it asks the registry with RegistryClient and reads the answers with ConfigSection.
target_sources(web_gateway PRIVATE RegistryArea.cpp)
target_link_libraries(web_gateway PRIVATE registry_client config_section)
