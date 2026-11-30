#include "WebChild.hpp"

#include "ConfigSection.hpp"
#include "Logger.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <grp.h>
#include <pwd.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace web_child
{

namespace
{

// The child's exit code when it could not become the page: as a shell's for a command it could not run.
constexpr int child_setup_failed = 127;
constexpr std::size_t account_buffer_size = 16384;
constexpr std::string_view own_program = "/proc/self/exe";
constexpr long long milliseconds_per_second = 1000;
constexpr mode_t records_mode = 0750;

// Writes in the child between fork and exec, where only async-signal-safe calls may be made.
void WriteInChild(const char* text)
{
    const ssize_t ignored = ::write(STDERR_FILENO, text, std::strlen(text));
    static_cast<void>(ignored);
}

std::string Described(int status)
{
    if (WIFEXITED(status))
    {
        return "stopped with exit code " + std::to_string(WEXITSTATUS(status));
    }

    if (WIFSIGNALED(status))
    {
        return "was ended by signal " + std::to_string(WTERMSIG(status));
    }

    return "stopped";
}

long long Seconds(std::chrono::milliseconds span)
{
    return (span.count() + milliseconds_per_second - 1) / milliseconds_per_second;
}

} // namespace

WebSettings ReadWebSettings(config_section::ConfigSection& section)
{
    WebSettings settings{};
    settings.enabled = section.ReadBool("Enabled", true);
    settings.listenAddress = section.ReadString("Listen", default_listen_address);
    settings.port = section.ReadInt("Port", default_port, lowest_port, highest_port);
    settings.hostNames = section.ReadList("Hosts", ' ');
    settings.recordsFolder = section.ReadString("Records", default_records_folder);
    return settings;
}

std::vector<std::string> PageArguments(std::string_view program, const WebSettings& settings,
                                       std::string_view recordsFolder)
{
    std::vector<std::string> arguments{std::string{program}, "web", "--listen", settings.listenAddress, "--port",
                                       std::to_string(settings.port)};
    for (const std::string& name : settings.hostNames)
    {
        arguments.push_back("--host");
        arguments.push_back(name);
    }

    if (!recordsFolder.empty())
    {
        arguments.push_back("--records");
        arguments.push_back(std::string{recordsFolder});
    }
    return arguments;
}

std::optional<Account> FindAccount(std::string_view name)
{
    const std::string wanted{name};
    std::vector<char> buffer(account_buffer_size);
    passwd entry{};
    passwd* found = nullptr;
    if (::getpwnam_r(wanted.c_str(), &entry, buffer.data(), buffer.size(), &found) != 0 || found == nullptr)
    {
        return std::nullopt;
    }

    return Account{found->pw_uid, found->pw_gid, wanted};
}

FolderCode PrepareFolder(const std::string& folder, const std::optional<Account>& owner, std::string& error)
{
    std::error_code made{};
    std::filesystem::create_directories(folder, made);
    if (made)
    {
        error = folder + " could not be made: " + made.message();
        return FolderCode::NotMade;
    }

    if (!owner.has_value())
    {
        return FolderCode::Ok;
    }

    if (::chown(folder.c_str(), owner->uid, owner->gid) != 0 || ::chmod(folder.c_str(), records_mode) != 0)
    {
        error = folder + " could not be given to " + owner->name + ": " + std::strerror(errno);
        return FolderCode::NotHandedOver;
    }
    return FolderCode::Ok;
}

WebChild::WebChild(std::vector<std::string> arguments, std::optional<Account> account, Timing timing)
    : arguments{std::move(arguments)}
    , account{std::move(account)}
    , timing{timing}
{
}

WebChild::~WebChild()
{
    Stop();
}

void WebChild::Start()
{
    const std::lock_guard<std::mutex> lock{mutex};
    if (watcher.joinable() || stopping)
    {
        return;
    }

    watcher = std::thread{&WebChild::Watch, this};
}

void WebChild::Stop()
{
    std::unique_lock<std::mutex> lock{mutex};
    stopping = true;
    if (pid.has_value())
    {
        // The whole group: the page has no children of its own, but whatever it left behind goes with it.
        ::kill(-pid.value(), SIGTERM);
        const bool ended = changed.wait_for(lock, timing.stopTimeout, [this] { return !pid.has_value(); });
        if (!ended && pid.has_value())
        {
            ::kill(-pid.value(), SIGKILL);
        }
    }
    lock.unlock();
    changed.notify_all();

    if (watcher.joinable() && watcher.get_id() != std::this_thread::get_id())
    {
        watcher.join();
    }
}

std::optional<pid_t> WebChild::Pid() const
{
    const std::lock_guard<std::mutex> lock{mutex};
    return pid;
}

int WebChild::Starts() const
{
    const std::lock_guard<std::mutex> lock{mutex};
    return starts;
}

void WebChild::Watch()
{
    std::chrono::milliseconds delay = timing.firstRestartDelay;
    while (true)
    {
        pid_t started = -1;
        int forkError = 0;
        {
            const std::lock_guard<std::mutex> lock{mutex};
            if (stopping)
            {
                return;
            }

            started = Spawn();
            forkError = errno;
            if (started > 0)
            {
                pid = started;
                ++starts;
            }
        }
        changed.notify_all();

        const std::chrono::steady_clock::time_point startedAt = std::chrono::steady_clock::now();
        int status = 0;
        std::string what = "could not be started: " + std::string{std::strerror(forkError)};
        if (started > 0)
        {
            while (::waitpid(started, &status, 0) < 0 && errno == EINTR)
            {
            }
            what = Described(status);
            {
                const std::lock_guard<std::mutex> lock{mutex};
                pid.reset();
            }
            changed.notify_all();
        }

        std::unique_lock<std::mutex> lock{mutex};
        if (stopping)
        {
            return;
        }

        // The page ends with exit code 0 only when it is sent SIGINT or SIGTERM: someone stopped it on purpose.
        if (started > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0)
        {
            logger::Warning("The web page was stopped from outside the manager; it starts again with the manager");
            return;
        }

        if (std::chrono::steady_clock::now() - startedAt >= timing.steadyRun)
        {
            delay = timing.firstRestartDelay;
        }
        logger::Warning("The web page %s; it starts again in %lld s", what.c_str(), Seconds(delay));
        changed.wait_for(lock, delay, [this] { return stopping; });
        if (stopping)
        {
            return;
        }
        delay = std::min(delay * 2, timing.longestRestartDelay);
    }
}

pid_t WebChild::Spawn() const
{
    // Everything the child needs is made before fork: after it, a threaded program may only make
    // async-signal-safe calls until exec.
    std::vector<char*> argv;
    for (const std::string& argument : arguments)
    {
        argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);
    const pid_t parent = ::getpid();
    sigset_t noSignals;
    sigemptyset(&noSignals);

    const pid_t child = ::fork();
    if (child != 0)
    {
        if (child > 0)
        {
            // Also here, so the group exists before Stop can signal it, whichever of the two runs first.
            ::setpgid(child, child);
        }
        return child;
    }

    ::setpgid(0, 0);
    // The manager blocks SIGINT and SIGTERM for its signal thread, and exec keeps the mask.
    ::sigprocmask(SIG_SETMASK, &noSignals, nullptr);
    if (account.has_value())
    {
        if (::setgroups(0, nullptr) != 0 || ::setgid(account->gid) != 0 || ::setuid(account->uid) != 0)
        {
            WriteInChild("The web page could not change to its account.\n");
            ::_exit(child_setup_failed);
        }
    }

    // After the change of account, which clears it. The signal comes when the thread that forked ends.
    ::prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (::getppid() != parent)
    {
        ::_exit(0);
    }

    ::execv(argv[0], argv.data());
    WriteInChild("The web page's program could not be run.\n");
    ::_exit(child_setup_failed);
}

PageCode StartPage(const WebSettings& settings, std::unique_ptr<WebChild>& out)
{
    if (!settings.enabled)
    {
        logger::Info("The web page is off (Tepegoz: Web: Enabled: false)");
        return PageCode::Disabled;
    }

    std::error_code unknown{};
    const std::filesystem::path program = std::filesystem::read_symlink(own_program, unknown);
    if (unknown)
    {
        logger::Error("The web page cannot start: this program's own path is unknown: %s", unknown.message().c_str());
        return PageCode::NoProgram;
    }

    std::optional<Account> account{};
    if (::geteuid() == 0)
    {
        account = FindAccount(page_account);
        if (!account.has_value())
        {
            logger::Error("The web page cannot start: this machine has no account %s to run it as, and it does not "
                          "run as root", std::string{page_account}.c_str());
            return PageCode::NoAccount;
        }
    }

    std::string records = settings.recordsFolder;
    if (!records.empty())
    {
        std::string why{};
        if (PrepareFolder(records, account, why) != FolderCode::Ok)
        {
            logger::Warning("Recording logs from the web page is off: %s", why.c_str());
            records.clear();
        }
    }

    out = std::make_unique<WebChild>(PageArguments(program.string(), settings, records), account, Timing{});
    out->Start();
    logger::Info("The web page is served on %s, port %d, as %s%s%s", settings.listenAddress.c_str(), settings.port,
                 account.has_value() ? account->name.c_str() : "this process's account",
                 records.empty() ? "" : "; recordings go into ", records.c_str());
    return PageCode::Ok;
}

} // namespace web_child
