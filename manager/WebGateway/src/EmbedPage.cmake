# Writes OUTPUT, a C++ source that holds each of FILES (full paths, separated by '|') as an array of bytes, under
# its file name. Run at build time with cmake -P, so a changed page file is compiled in again.

string(REPLACE "|" ";" paths "${FILES}")

set(arrays "")
set(entries "")
set(index 0)
foreach(path IN LISTS paths)
    get_filename_component(name "${path}" NAME)
    file(READ "${path}" hex HEX)
    string(LENGTH "${hex}" hex_length)
    if(hex_length EQUAL 0)
        message(FATAL_ERROR "${path} is empty: an empty file cannot be compiled in.")
    endif()
    # 24 bytes a line: a line break after every 48 hex digits, then each pair of digits becomes one byte.
    string(REGEX REPLACE "(................................................)" "\\1\n    " hex "${hex}")
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
    string(APPEND arrays "const unsigned char file_${index}[] = {\n    ${bytes}\n};\n\n")
    string(APPEND entries
           "    PageFile{\"${name}\", std::string_view{reinterpret_cast<const char*>(file_${index}), sizeof(file_${index})}},\n")
    math(EXPR index "${index} + 1")
endforeach()

file(WRITE "${OUTPUT}"
"// Written by EmbedPage.cmake from the page folder. Do not edit: change the page's files instead.
#include \"PageFiles.hpp\"

#include <span>
#include <string_view>

namespace web_gateway
{

namespace
{

${arrays}const PageFile files[] = {
${entries}};

} // namespace

std::span<const PageFile> PageFiles()
{
    return files;
}

} // namespace web_gateway
")
