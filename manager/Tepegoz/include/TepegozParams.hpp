#pragma once
#include "Process.hpp"
#include <filesystem>
#include <vector>
#include "WorkMode.hpp"
#include "ConfigSection.hpp"
#include "ConfigSource.hpp"
#include "Logger.hpp"
#include "WebChild.hpp"
namespace tepegoz
{

struct TepegozParams
{
    WorkMode workMode = WorkMode::Manual;
    logger::Level logLevel = logger::Level::Debug; // [Tepegoz] LogLevel
    bool remoteRegistration = false; // [Tepegoz] RemoteRegistration, read at start-up only
    web_child::WebSettings web; // [Tepegoz] Web, read at start-up only
    std::vector<Process> processList;
    config_section::ConfigValue document; // what the services were built from: "start all" builds them again
    // Where document was read, so that it can be read again. Empty when it was not read from a file.
    config_source::ConfigSource source{std::filesystem::path{}};
    // Where each item of document's Services was defined: the main file or a file in its services.d.
    std::vector<config_source::ServiceOrigin> origins;
};

} // namespace tepegoz
