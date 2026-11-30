#pragma once

#include <span>
#include <string_view>

namespace web_gateway
{

// One file of the page, compiled into the program.
struct PageFile
{
    // The file's name in the page folder, such as "index.html".
    std::string_view name;
    std::string_view content;
};

// Defined in PageFiles.cpp, which the build writes from the page folder (EmbedPage.cmake).
std::span<const PageFile> PageFiles();

} // namespace web_gateway
