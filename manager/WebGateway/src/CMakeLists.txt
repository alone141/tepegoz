# The page's files are compiled into the library, so the program needs nothing installed beside it. EmbedPage.cmake
# writes them into PageFiles.cpp as arrays of bytes, at build time and again whenever one of them changes.
set(page_dir ${CMAKE_CURRENT_SOURCE_DIR}/../page)
set(page_files index.html goz.css goz.js)
list(TRANSFORM page_files PREPEND ${page_dir}/ OUTPUT_VARIABLE page_paths)
list(JOIN page_files "|" page_names)
set(page_source ${CMAKE_CURRENT_BINARY_DIR}/PageFiles.cpp)
add_custom_command(
    OUTPUT ${page_source}
    COMMAND ${CMAKE_COMMAND} -DPAGE_DIR=${page_dir} -DFILES=${page_names} -DOUTPUT=${page_source}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/EmbedPage.cmake
    DEPENDS ${page_paths} ${CMAKE_CURRENT_SOURCE_DIR}/EmbedPage.cmake
    COMMENT "Compiling the page's files into PageFiles.cpp"
    VERBATIM)

add_library(web_gateway STATIC WebGateway.cpp ${page_source})
target_include_directories(web_gateway PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
# PageFiles.hpp, for the written PageFiles.cpp in the build folder.
target_include_directories(web_gateway PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# The header names no HTTP, ZeroMQ or report type. Only WebGateway.cpp includes httplib.h, which takes the
# compiler about 13 s.
target_link_libraries(web_gateway PRIVATE status_client status_table service_registry cppzmq-static cpp_httplib)
