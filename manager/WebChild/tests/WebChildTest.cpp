#include <gtest/gtest.h>

#include "WebChild.hpp"

#include "ConfigSection.hpp"
#include "Logger.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <sys/types.h>
#include <unistd.h>

namespace
{

constexpr std::chrono::milliseconds short_delay{50};
constexpr std::chrono::milliseconds short_stop{300};
constexpr std::chrono::milliseconds patience{5000};
constexpr std::chrono::milliseconds poll_interval{20};
constexpr std::chrono::milliseconds longer_than_the_delays{500};
constexpr int failing_starts = 3;

// Delays short enough for a test, and a steady run no test reaches.
web_child::Timing ShortTiming()
{
    web_child::Timing timing{};
    timing.firstRestartDelay = short_delay;
    timing.longestRestartDelay = short_delay * 2;
    timing.stopTimeout = short_stop;
    return timing;
}

// The watcher logs each restart as a warning; the tests that make it restart keep the log to errors.
class QuietLog
{
public:
    QuietLog()
    {
        logger::Logger::Instance().SetMinimum(logger::Level::Error);
    }

    ~QuietLog()
    {
        logger::Logger::Instance().SetMinimum(logger::Level::Debug);
    }

    QuietLog(const QuietLog&) = delete;
    QuietLog& operator=(const QuietLog&) = delete;
};

bool WaitFor(const std::function<bool()>& done)
{
    const std::chrono::steady_clock::time_point until = std::chrono::steady_clock::now() + patience;
    while (!done())
    {
        if (std::chrono::steady_clock::now() >= until)
        {
            return false;
        }
        std::this_thread::sleep_for(poll_interval);
    }
    return true;
}

bool Exists(pid_t pid)
{
    return ::kill(pid, 0) == 0 || errno == EPERM;
}

web_child::WebSettings Read(const std::string& yaml, std::vector<std::string>& problems)
{
    config_section::ConfigValue value{};
    std::string error{};
    EXPECT_EQ(config_section::ParseConfigText(yaml, value, error), config_section::LoadCode::Ok) << error;
    config_section::ConfigSection section{value, "Tepegoz: Web"};
    const web_child::WebSettings settings = web_child::ReadWebSettings(section);
    problems = section.Problems();
    return settings;
}

web_child::WebChild Shell(const std::string& script)
{
    return web_child::WebChild{{"/bin/sh", "-c", script}, std::nullopt, ShortTiming()};
}

} // namespace

TEST(WebChildTest, EmptySectionKeepsTheDefaults)
{
    std::vector<std::string> problems{};
    const web_child::WebSettings settings = Read("{}", problems);
    EXPECT_TRUE(problems.empty());
    EXPECT_TRUE(settings.enabled);
    EXPECT_EQ(settings.listenAddress, web_child::default_listen_address);
    EXPECT_EQ(settings.port, web_child::default_port);
    EXPECT_TRUE(settings.hostNames.empty());
    EXPECT_EQ(settings.recordsFolder, web_child::default_records_folder);
}

TEST(WebChildTest, ReadsEveryKey)
{
    std::vector<std::string> problems{};
    const web_child::WebSettings settings = Read("Enabled: false\nListen: 127.0.0.1\nPort: 8080\n"
                                                 "Hosts: [tepegoz.example.org, panel]\nRecords: /srv/records\n",
                                                 problems);
    EXPECT_TRUE(problems.empty());
    EXPECT_FALSE(settings.enabled);
    EXPECT_EQ(settings.listenAddress, "127.0.0.1");
    EXPECT_EQ(settings.port, 8080);
    EXPECT_EQ(settings.hostNames, (std::vector<std::string>{"tepegoz.example.org", "panel"}));
    EXPECT_EQ(settings.recordsFolder, "/srv/records");
}

TEST(WebChildTest, PortOutOfRangeIsKeptInRangeAndReported)
{
    std::vector<std::string> problems{};
    const web_child::WebSettings settings = Read("Port: 70000\n", problems);
    EXPECT_EQ(settings.port, web_child::highest_port);
    EXPECT_FALSE(problems.empty());
}

TEST(WebChildTest, UnknownKeyIsReported)
{
    std::vector<std::string> problems{};
    Read("Prot: 8080\n", problems);
    ASSERT_EQ(problems.size(), 1u);
    EXPECT_NE(problems.front().find("Prot"), std::string::npos) << problems.front();
}

TEST(WebChildTest, EmptyRecordsTurnsRecordingOff)
{
    std::vector<std::string> problems{};
    const web_child::WebSettings settings = Read("Records: \"\"\n", problems);
    EXPECT_TRUE(problems.empty());
    EXPECT_TRUE(settings.recordsFolder.empty());
}

TEST(WebChildTest, ArgumentsServeEveryAddressByDefault)
{
    const std::vector<std::string> arguments = web_child::PageArguments("/usr/bin/tepegoz", {}, "");
    EXPECT_EQ(arguments, (std::vector<std::string>{"/usr/bin/tepegoz", "web", "--listen", "0.0.0.0", "--port",
                                                   "6672"}));
}

TEST(WebChildTest, ArgumentsCarryHostsAndRecords)
{
    web_child::WebSettings settings{};
    settings.port = 8080;
    settings.hostNames = {"a.example.org", "b"};
    const std::vector<std::string> arguments = web_child::PageArguments("/usr/bin/tepegoz", settings, "/srv/rec");
    EXPECT_EQ(arguments, (std::vector<std::string>{"/usr/bin/tepegoz", "web", "--listen", "0.0.0.0", "--port",
                                                   "8080", "--host", "a.example.org", "--host", "b", "--records",
                                                   "/srv/rec"}));
}

TEST(WebChildTest, FindsRoot)
{
    const std::optional<web_child::Account> root = web_child::FindAccount("root");
    ASSERT_TRUE(root.has_value());
    EXPECT_EQ(root->uid, 0u);
    EXPECT_EQ(root->name, "root");
}

TEST(WebChildTest, UnknownAccountIsNotFound)
{
    EXPECT_FALSE(web_child::FindAccount("no-such-account-of-tepegoz").has_value());
}

TEST(WebChildTest, PrepareFolderMakesTheFolderAndItsParents)
{
    const std::filesystem::path top =
        std::filesystem::temp_directory_path() / ("web_child_test_" + std::to_string(::getpid()));
    const std::filesystem::path folder = top / "var" / "records";
    std::string error{};
    EXPECT_EQ(web_child::PrepareFolder(folder.string(), std::nullopt, error), web_child::FolderCode::Ok) << error;
    EXPECT_TRUE(std::filesystem::is_directory(folder));
    std::error_code ignored{};
    std::filesystem::remove_all(top, ignored);
}

TEST(WebChildTest, PrepareFolderReportsAFolderThatCannotBeMade)
{
    std::string error{};
    EXPECT_EQ(web_child::PrepareFolder("/proc/web_child_test/records", std::nullopt, error),
              web_child::FolderCode::NotMade);
    EXPECT_FALSE(error.empty());
}

TEST(WebChildTest, ChildRunsInAGroupOfItsOwnUntilStopped)
{
    web_child::WebChild child{{"/bin/sleep", "30"}, std::nullopt, ShortTiming()};
    child.Start();
    ASSERT_TRUE(WaitFor([&child] { return child.Pid().has_value(); }));
    const pid_t pid = child.Pid().value();
    EXPECT_TRUE(Exists(pid));
    EXPECT_EQ(::getpgid(pid), pid);

    child.Stop();
    EXPECT_FALSE(child.Pid().has_value());
    EXPECT_FALSE(Exists(pid));
    EXPECT_EQ(child.Starts(), 1);
}

TEST(WebChildTest, FailedChildIsStartedAgain)
{
    const QuietLog quiet{};
    web_child::WebChild child = Shell("exit 3");
    child.Start();
    EXPECT_TRUE(WaitFor([&child] { return child.Starts() >= failing_starts; }));
    child.Stop();
}

TEST(WebChildTest, ChildStoppedOnPurposeIsNotStartedAgain)
{
    const QuietLog quiet{};
    web_child::WebChild child = Shell("exit 0");
    child.Start();
    ASSERT_TRUE(WaitFor([&child] { return child.Starts() == 1 && !child.Pid().has_value(); }));
    std::this_thread::sleep_for(longer_than_the_delays);
    EXPECT_EQ(child.Starts(), 1);
    child.Stop();
}

TEST(WebChildTest, ChildThatIgnoresSigtermIsKilled)
{
    web_child::WebChild child = Shell("trap '' TERM; while true; do sleep 0.05; done");
    child.Start();
    ASSERT_TRUE(WaitFor([&child] { return child.Pid().has_value(); }));
    const pid_t pid = child.Pid().value();

    const std::chrono::steady_clock::time_point before = std::chrono::steady_clock::now();
    child.Stop();
    EXPECT_LT(std::chrono::steady_clock::now() - before, patience);
    EXPECT_FALSE(Exists(pid));
}

TEST(WebChildTest, StopBeforeStartDoesNothing)
{
    web_child::WebChild child{{"/bin/sleep", "30"}, std::nullopt, ShortTiming()};
    child.Stop();
    child.Start();
    EXPECT_EQ(child.Starts(), 0);
    EXPECT_FALSE(child.Pid().has_value());
}
