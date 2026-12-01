#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace status_table
{
class StatusTable;
} // namespace status_table

namespace web_gateway
{

constexpr std::string_view default_reports_endpoint = "tcp://127.0.0.1:6667";
constexpr std::string_view default_commands_endpoint = "tcp://127.0.0.1:5557";
constexpr std::string_view default_journal_endpoint = "tcp://127.0.0.1:6670";
// Where the network manager, the broker, publishes its status and events.
constexpr std::string_view default_broker_endpoint = "tcp://127.0.0.1:6669";
constexpr std::string_view default_registry_endpoint = "tcp://127.0.0.1:6671";
// This machine only, unless the gateway is told to listen on another address.
constexpr std::string_view default_listen_address = "127.0.0.1";
constexpr int default_port = 6672;
// As a port: whichever one is free. Port() tells which it became.
constexpr int any_free_port = 0;
// Each open stream of events holds one of the server's threads, so their number has a limit.
constexpr int max_streams = 16;
// Without anything new for this long, a stream says how long the manager has been quiet.
constexpr std::chrono::milliseconds quiet_period{1000};
// How long a command waits for the manager's answer, as in Göz.
constexpr std::chrono::milliseconds default_command_timeout{10000};
// How long a read of the logs waits for the journal server, which gives journalctl 5 s, as in Göz.
constexpr std::chrono::milliseconds default_journal_timeout{7000};
// How long a request to the service registry waits for its answer, as tepegoz add and the others do.
constexpr std::chrono::milliseconds default_registry_timeout{10000};
// The request header with the name the person gave, percent-encoded UTF-8. A request that changes something must
// have it. A browser sends such a header only to the page's own server, which is also what keeps other sites out.
constexpr std::string_view user_header = "X-Tepegoz-User";
constexpr std::size_t max_user_bytes = 64;
// The actions kept for the page's activity list.
constexpr std::size_t max_actions = 200;

// Where the manager is, and where and how the page is served.
struct Settings
{
    std::string reports{default_reports_endpoint};
    std::string commands{default_commands_endpoint};
    std::string journal{default_journal_endpoint};
    std::string broker{default_broker_endpoint};
    std::string listenAddress{default_listen_address};
    // More names the page may be reached by, besides this machine's own; see HostNames.
    std::vector<std::string> extraHostNames;
    int port = default_port;
    std::chrono::milliseconds commandTimeout = default_command_timeout;
    std::chrono::milliseconds journalTimeout = default_journal_timeout;
    // The folder that holds the recordings of logs, a folder for each. Empty: recording is off.
    std::string recordsFolder;
    // The manager's service registry, which the page registers services through.
    std::string registry{default_registry_endpoint};
    std::chrono::milliseconds registryTimeout = default_registry_timeout;
};

enum class StartCode
{
    Ok,
    AlreadyStarted,
    BindFailed,
};

enum class UserCode
{
    Ok,
    Missing,
    Malformed,
    TooLong,
};

/**
 * @brief Write the newest report as the JSON the page reads: each service's figures, and the texts tepegoz status
 *        shows for them.
 * @param table The table that took the report. Its CPU figures need two reports of the same process.
 * @param machine The name of the manager's machine.
 * @return One JSON object on one line: the machine and a list of its services.
 */
std::string ServicesJson(const status_table::StatusTable& table, std::string_view machine);

/**
 * @brief List the names a request may give in its Host header to reach this gateway.
 * @param listenAddress The address the gateway listens on. On 0.0.0.0 or :: the machine's name, the addresses of
 *        its interfaces, and the names DNS gives those addresses (such as the machine's full name, waited for at
 *        most 3 s) are added.
 * @param extra More names, such as an alias the machine has in DNS.
 * @return localhost, 127.0.0.1, [::1], @p listenAddress and the rest, each once. IPv6 addresses are in brackets.
 */
std::vector<std::string> HostNames(std::string_view listenAddress, const std::vector<std::string>& extra);

/**
 * @brief Tell whether a Host header names this gateway. Only the name counts against DNS rebinding: the port is
 *        not compared, so that the page still opens through a port forward, an SSH tunnel or NAT.
 * @param host The value, such as "localhost:6672" or "[::1]:6672".
 * @param names The names it may give, as HostNames returns them. Letter case does not count.
 * @return true for one of @p names, with or without a port; false for another name or a malformed port.
 */
bool IsOwnHost(std::string_view host, const std::vector<std::string>& names);

/**
 * @brief Tell whether a request's Origin is the page the browser asked for, so that a page on another site, or on
 *        another port of this machine, cannot send commands.
 * @param origin The Origin header, such as "http://localhost:6672".
 * @param host The request's Host header, which IsOwnHost has accepted.
 * @return true when @p origin is http:// followed by @p host, port included. Letter case does not count.
 */
bool IsOwnOrigin(std::string_view origin, std::string_view host);

// out is the decoded name; the code says what is wrong when there is none.
/**
 * @brief Read the name a person gave from the value of user_header.
 * @param header The header's value: UTF-8, percent-encoded. Blanks around the name are dropped.
 * @param out Receives the name on success.
 * @return UserCode::Ok; Missing for an empty value; Malformed for bad encoding, invalid UTF-8 or a control
 *         character; TooLong beyond max_user_bytes.
 */
UserCode ReadUser(std::string_view header, std::string& out);

/**
 * @brief Read the manager's RemoteRegistration from the service registry's answer to version.
 * @param versionJson The answer's JSON object.
 * @return Its remoteRegistration, or std::nullopt when it has none, as the answer of a manager older than the page.
 */
std::optional<bool> RemoteRegistrationOf(std::string_view versionJson);

/**
 * @brief Tell whether a request from an address may change what the service registry holds.
 * @param remoteAddress Where the request came from, as the server saw it.
 * @param remoteRegistration The manager's RemoteRegistration.
 * @return true from this machine, whatever the setting; from any other address only with @p remoteRegistration.
 */
bool RegistryChangeAllowed(std::string_view remoteAddress, bool remoteRegistration);

// Serves the page and the manager's reports over HTTP, and passes the page's commands to the manager. It follows
// the reports on a thread of its own.
class WebGateway
{
public:
    /**
     * @brief Keep the settings. Nothing is opened before Start.
     * @param settings Where the manager is and where the page is served.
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
 * @param settings Where the manager is and where the page is served.
 * @return StartCode::Ok after a signal stopped it, or BindFailed when the address and port cannot be opened.
 */
StartCode ServeUntilSignalled(const Settings& settings);

} // namespace web_gateway
