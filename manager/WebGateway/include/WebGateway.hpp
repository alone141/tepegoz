#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <string_view>

namespace status_table
{
class StatusTable;
} // namespace status_table

namespace web_gateway
{

constexpr std::string_view default_reports_endpoint = "tcp://127.0.0.1:6667";
// This machine only: the trial has no login, so nothing else may reach it.
constexpr std::string_view default_listen_address = "127.0.0.1";
constexpr int default_port = 6672;
// As a port: whichever one is free. Port() tells which it became.
constexpr int any_free_port = 0;
// Each open stream of events holds one of the server's threads, so their number has a limit.
constexpr int max_streams = 16;
// Without a new report for this long, a stream says how long it has been quiet.
constexpr std::chrono::milliseconds quiet_period{1000};

// Where the manager's reports come from and where the page is served.
struct Settings
{
    std::string reports{default_reports_endpoint};
    std::string listenAddress{default_listen_address};
    int port = default_port;
};

enum class StartCode
{
    Ok,
    AlreadyStarted,
    BindFailed,
};

/**
 * @brief Write the newest report as the JSON the page reads, with the texts tepegoz status would show.
 * @param table The table that took the report. Its CPU figures need two reports of the same process.
 * @param machine The name of the manager's machine.
 * @return One JSON object on one line: the machine and a list of its services.
 */
std::string ServicesJson(const status_table::StatusTable& table, std::string_view machine);

/**
 * @brief Tell whether a request's Host header names this gateway, so another site's name cannot stand in for it.
 * @param host The header's value, such as "localhost:6672".
 * @param listenAddress The address the gateway listens on.
 * @param port The port it listens on.
 * @return true for localhost, 127.0.0.1, [::1] or @p listenAddress with @p port; without a port only on port 80.
 */
bool IsOwnHost(std::string_view host, std::string_view listenAddress, int port);

// Serves the page and the manager's reports over HTTP. It follows the reports on a thread of its own.
class WebGateway
{
public:
    /**
     * @brief Keep the settings. Nothing is opened before Start.
     * @param settings Where the reports come from and where the page is served.
     */
    explicit WebGateway(Settings settings);

    ~WebGateway();

    WebGateway(const WebGateway&) = delete;
    WebGateway& operator=(const WebGateway&) = delete;
    WebGateway(WebGateway&&) noexcept;
    WebGateway& operator=(WebGateway&&) noexcept;

    /**
     * @brief Open the port and begin serving and following the reports.
     * @return StartCode::Ok, AlreadyStarted, or BindFailed when the address and port cannot be opened.
     */
    StartCode Start();

    // Stopping cannot fail, so it returns nothing.
    /**
     * @brief Close the port and end every open stream. Does nothing before Start.
     */
    void Stop();

    /**
     * @brief Return the port the page is served on.
     * @return The port, or 0 before a successful Start.
     */
    int Port() const;

private:
    class Engine;

    std::unique_ptr<Engine> engine;
};

/**
 * @brief Serve until the process gets SIGINT or SIGTERM, printing where the page is. Call it before any thread starts.
 * @param settings Where the reports come from and where the page is served.
 * @return StartCode::Ok after a signal stopped it, or BindFailed when the address and port cannot be opened.
 */
StartCode ServeUntilSignalled(const Settings& settings);

} // namespace web_gateway
