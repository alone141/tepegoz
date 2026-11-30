#pragma once

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sys/types.h>

namespace config_section
{

class ConfigSection;

} // namespace config_section

namespace web_child
{

// The page is served on every address of the machine unless the configuration says otherwise.
constexpr std::string_view default_listen_address = "0.0.0.0";
constexpr int default_port = 6672;
constexpr int lowest_port = 1;
constexpr int highest_port = 65535;
constexpr std::string_view default_records_folder = "/var/lib/tepegoz/records";
// The account the page runs as when the manager runs as root.
constexpr std::string_view page_account = "nobody";
constexpr std::chrono::milliseconds first_restart_delay{1000};
constexpr std::chrono::milliseconds longest_restart_delay{30000};
// A page that ran this long before it stopped is started again after the first delay, not a longer one.
constexpr std::chrono::milliseconds steady_run{60000};
constexpr std::chrono::milliseconds default_stop_timeout{5000};

// The manager's Tepegoz: Web section.
struct WebSettings
{
    bool enabled = true;
    std::string listenAddress{default_listen_address};
    int port = default_port;
    // More names the page may be reached by, besides the machine's own name and addresses.
    std::vector<std::string> hostNames;
    // Empty: recording logs from the page is off.
    std::string recordsFolder{default_records_folder};
};

// An account to run the page as.
struct Account
{
    uid_t uid = 0;
    gid_t gid = 0;
    std::string name;
};

// How long the watcher waits; the tests shorten these.
struct Timing
{
    std::chrono::milliseconds firstRestartDelay = first_restart_delay;
    std::chrono::milliseconds longestRestartDelay = longest_restart_delay;
    std::chrono::milliseconds steadyRun = steady_run;
    std::chrono::milliseconds stopTimeout = default_stop_timeout;
};

enum class PageCode
{
    Ok,
    Disabled,
    NoProgram,
    NoAccount,
};

enum class FolderCode
{
    Ok,
    NotMade,
    NotHandedOver,
};

/**
 * @brief Read the manager's Tepegoz: Web section.
 * @param section The section. Problems, such as a port out of range or an unknown key, stay in it.
 * @return The settings, with the default of each key that is missing.
 */
WebSettings ReadWebSettings(config_section::ConfigSection& section);

/**
 * @brief Build the command line that serves the page: @p program web and its options.
 * @param program Path of the program to run, this binary.
 * @param settings Where the page is served and the names it may be reached by.
 * @param recordsFolder Folder for recordings of logs. Empty leaves recording off.
 * @return The arguments, the program first.
 */
std::vector<std::string> PageArguments(std::string_view program, const WebSettings& settings,
                                       std::string_view recordsFolder);

/**
 * @brief Look up an account of this machine by name.
 * @param name The account's name, such as nobody.
 * @return The account, or std::nullopt when the machine has none of that name.
 */
std::optional<Account> FindAccount(std::string_view name);

/**
 * @brief Make @p folder and its parents, and give @p folder to @p owner.
 * @param folder The folder to make. One that exists is kept as it is, but for its owner.
 * @param owner The account that writes into it, or std::nullopt to keep the owner as it is.
 * @param error Receives what went wrong on a failure.
 * @return FolderCode::Ok when the folder exists and belongs to @p owner, otherwise the failure.
 */
FolderCode PrepareFolder(const std::string& folder, const std::optional<Account>& owner, std::string& error);

// Runs one program as a child process and runs it again when it stops, until Stop. The child gets a process group
// of its own, so a Ctrl+C in the manager's terminal reaches the manager alone, and it is ended with the thread
// that started it, so it does not outlive the manager.
class WebChild
{
public:
    /**
     * @brief Keep what to run; nothing runs before Start.
     * @param arguments The program's path and its arguments.
     * @param account The account to run it as, or std::nullopt for this process's own. Changing to an account
     *        needs root.
     * @param timing The delays before starting again and the time a stop waits.
     */
    WebChild(std::vector<std::string> arguments, std::optional<Account> account, Timing timing);

    /**
     * @brief Stop the child, as Stop does.
     */
    ~WebChild();

    // Neither copied nor moved: the watcher thread holds this object.
    WebChild(const WebChild&) = delete;
    WebChild& operator=(const WebChild&) = delete;
    WebChild(WebChild&&) = delete;
    WebChild& operator=(WebChild&&) = delete;

    /**
     * @brief Start the child, and a thread that starts it again whenever it stops with a failure.
     */
    void Start();

    /**
     * @brief Send the child SIGTERM, wait for it, and SIGKILL it after the stop timeout. It is not started again.
     */
    void Stop();

    /**
     * @brief Return the process id of the running child.
     * @return The id, or std::nullopt while no child runs.
     */
    std::optional<pid_t> Pid() const;

    /**
     * @brief Count the times the child was started.
     * @return The count.
     */
    int Starts() const;

private:
    void Watch();
    pid_t Spawn() const;

    std::vector<std::string> arguments;
    std::optional<Account> account;
    Timing timing;
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::optional<pid_t> pid;
    bool stopping = false;
    int starts = 0;
    std::thread watcher;
};

/**
 * @brief Start the web page as a child of this binary, as WebSettings says, and log where it is served.
 * @param settings The manager's Tepegoz: Web section.
 * @param out Receives the running child on success.
 * @return PageCode::Ok when the page was started, otherwise why not.
 */
PageCode StartPage(const WebSettings& settings, std::unique_ptr<WebChild>& out);

} // namespace web_child
