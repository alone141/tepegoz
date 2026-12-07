#include <gtest/gtest.h>

#include "WebGateway.hpp"
#include "ConfigSection.hpp"
#include "GatewayTestSupport.hpp"
#include "JournalServer.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <httplib.h>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <zmq.hpp>
#include <zmq_addon.hpp>

namespace
{

using gateway_test::Holds;
using gateway_test::SettingsFor;
using gateway_test::bad_request;
using gateway_test::gateway_timeout;
using gateway_test::loopback;
using gateway_test::no_manager;
using gateway_test::ok;

constexpr int internal_error = 500;
constexpr int bad_gateway = 502;
constexpr std::chrono::milliseconds short_journal_timeout{300};
constexpr std::chrono::milliseconds stand_in_poll{10};
constexpr std::string_view unit_parent = "/system.slice/tepegoz.service";
constexpr int manager_pid = 4242;
constexpr const char* missing = "<missing>";
// A status that is neither "ok" nor "error".
constexpr std::string_view odd_status = "maybe";
constexpr std::string_view odd_payload = "x";

// A folder of stand-in programs and files, removed with the test.
class ScriptFolder
{
public:
    ScriptFolder()
    {
        char pattern[] = "/tmp/log_area_test_XXXXXX";
        const char* made = ::mkdtemp(pattern);
        path = made != nullptr ? std::filesystem::path{made} : std::filesystem::path{};
    }

    ~ScriptFolder()
    {
        std::error_code ignored{};
        std::filesystem::remove_all(path, ignored);
    }

    ScriptFolder(const ScriptFolder&) = delete;
    ScriptFolder& operator=(const ScriptFolder&) = delete;

    std::string Add(const std::string& name, const std::string& body) const
    {
        const std::filesystem::path script = path / name;
        std::ofstream{script} << "#!/bin/sh\n" << body;
        std::filesystem::permissions(script, std::filesystem::perms::owner_all);
        return script.string();
    }

    void Write(const std::string& name, const std::string& content) const
    {
        const std::filesystem::path file = path / name;
        std::filesystem::create_directories(file.parent_path());
        std::ofstream{file, std::ios::binary} << content;
    }

    std::vector<std::string> Lines(const std::string& name) const
    {
        std::ifstream file{path / name};
        std::vector<std::string> lines{};
        for (std::string line{}; std::getline(file, line);)
        {
            lines.push_back(line);
        }
        return lines;
    }

    bool Has(const std::string& name) const
    {
        std::error_code ignored{};
        return std::filesystem::exists(path / name, ignored);
    }

    std::filesystem::path path;
};

// A manager in tepegoz.service, as the journal server sees it.
journal_server::ManagerIdentity InUnit()
{
    return journal_server::IdentityFromCgroup(unit_parent, manager_pid);
}

// A manager started outside systemd: it has no unit.
journal_server::ManagerIdentity OutsideUnit()
{
    return journal_server::IdentityFromCgroup("/", manager_pid);
}

// The cgroups and /proc of the manager in the folder: alpha runs pid 10, and pid 20, which has gone; beta's cgroup is
// empty.
journal_server::SystemPaths FakeSystem(const ScriptFolder& folder)
{
    const std::string parent = "cgroup" + std::string{unit_parent};
    folder.Write(parent + "/task_pm/cgroup.procs", "4242\n");
    folder.Write(parent + "/task_alpha/cgroup.procs", "20\n10\n");
    folder.Write(parent + "/task_beta/cgroup.procs", "");
    folder.Write("proc/10/comm", "python3\n");
    folder.Write("proc/10/status", "Name:\tpython3\nVmRSS:\t    2048 kB\n");
    folder.Write("proc/10/cmdline", std::string{"python3"} + '\0' + "/opt/main.py" + '\0');
    journal_server::SystemPaths paths{};
    paths.cgroupRoot = folder.path / "cgroup";
    paths.procRoot = folder.path / "proc";
    return paths;
}

// A journal server whose journalctl writes its arguments to args.txt and prints journal.txt, and whose systemctl
// prints a status line.
journal_server::JournalServer StartedServer(const ScriptFolder& folder, journal_server::ManagerIdentity manager)
{
    folder.Write("journal.txt", "");
    const std::string journalctl = folder.Add("journalctl",
                                              "printf '%s\\n' \"$@\" > \"$(dirname \"$0\")/args.txt\"\n"
                                              "cat \"$(dirname \"$0\")/journal.txt\"\n");
    const std::string systemctl = folder.Add("systemctl", "echo 'Active: active (running)'\n");
    journal_server::JournalServer server{"tcp://127.0.0.1:*", std::move(manager), journalctl, systemctl,
                                         FakeSystem(folder)};
    std::string error{};
    EXPECT_EQ(server.Start(error), journal_server::StartCode::Ok) << error;
    return server;
}

web_gateway::Settings JournalSettings(const std::string& journal)
{
    web_gateway::Settings settings = SettingsFor(no_manager);
    settings.journal = journal;
    settings.journalTimeout = short_journal_timeout;
    return settings;
}

httplib::Result Ask(int port, const std::string& path, const httplib::Params& params = {})
{
    httplib::Client client{loopback, port};
    return client.Get(path, params, httplib::Headers{});
}

// A gateway that reads the logs from a real journal server, which runs the stand-ins of the folder.
class LogFixture
{
public:
    explicit LogFixture(journal_server::ManagerIdentity manager = InUnit())
        : server{StartedServer(folder, std::move(manager))}
        , gateway{JournalSettings(server.BoundEndpoint())}
    {
    }

    bool Started()
    {
        return gateway.Start() == web_gateway::StartCode::Ok;
    }

    httplib::Result Get(const std::string& path, const httplib::Params& params = {})
    {
        return Ask(gateway.Port(), path, params);
    }

    ScriptFolder folder;
    journal_server::JournalServer server;
    web_gateway::WebGateway gateway;
};

// A stand-in on the journal server's port that answers every request with two frames no journal server sends.
class OddServer
{
public:
    OddServer()
    {
        router.set(zmq::sockopt::linger, 0);
        router.bind("tcp://127.0.0.1:*");
        endpoint = router.get(zmq::sockopt::last_endpoint);
        thread = std::thread{[this] { Run(); }};
    }

    ~OddServer()
    {
        running = false;
        thread.join();
    }

    OddServer(const OddServer&) = delete;
    OddServer& operator=(const OddServer&) = delete;

    std::string endpoint;

private:
    void Run()
    {
        while (running)
        {
            zmq::pollitem_t items[] = {{router.handle(), 0, ZMQ_POLLIN, 0}};
            zmq::poll(items, 1, stand_in_poll);
            std::vector<zmq::message_t> frames{};
            if ((items[0].revents & ZMQ_POLLIN) == 0 ||
                !zmq::recv_multipart(router, std::back_inserter(frames), zmq::recv_flags::dontwait).has_value() ||
                frames.size() < 2)
            {
                continue;
            }

            // The client's identity, and the empty frame a REQ client puts after it.
            const std::string identity = frames[0].to_string();
            (void)router.send(zmq::buffer(identity), zmq::send_flags::sndmore);
            (void)router.send(zmq::message_t{}, zmq::send_flags::sndmore);
            (void)router.send(zmq::buffer(odd_status), zmq::send_flags::sndmore);
            (void)router.send(zmq::buffer(odd_payload), zmq::send_flags::none);
        }
    }

    zmq::context_t context{1};
    zmq::socket_t router{context, zmq::socket_type::router};
    std::atomic<bool> running{true};
    std::thread thread;
};

config_section::ConfigValue Parsed(const std::string& json)
{
    config_section::ConfigValue document{};
    std::string error{};
    EXPECT_EQ(config_section::ParseConfigText(json, document, error), config_section::LoadCode::Ok) << error << json;
    return document;
}

// The text of a field, or missing without one.
std::string Field(const config_section::ConfigValue& value, std::string_view key)
{
    const config_section::ConfigValue* found = config_section::FindValue(value, key);
    return found != nullptr ? found->text : std::string{missing};
}

const config_section::ConfigValue& Children(const config_section::ConfigValue& value, std::string_view key)
{
    static const config_section::ConfigValue none{};
    const config_section::ConfigValue* found = config_section::FindValue(value, key);
    return found != nullptr ? *found : none;
}

// One line of journalctl -o json from process 10 on host box.
std::string EntryLine(const std::string& cursor, const std::string& micros, const std::string& message)
{
    return R"({"__CURSOR":")" + cursor + R"(","__REALTIME_TIMESTAMP":")" + micros +
           R"(","_HOSTNAME":"box","SYSLOG_IDENTIFIER":"app","_PID":"10","MESSAGE":)" + message + "}\n";
}

// One line of a services read, as journalctl writes it with --output-fields: its cursor, its time, the fields
// journalctl always adds, then @p fields.
std::string ServicesLine(const std::string& cursor, const std::string& micros, const std::string& fields)
{
    return R"({"__CURSOR":")" + cursor + R"(","__REALTIME_TIMESTAMP":")" + micros +
           R"(","__MONOTONIC_TIMESTAMP":"5","_BOOT_ID":"b0",)" + fields + "}\n";
}

// The _SYSTEMD_CGROUP field of a task of the manager in tepegoz.service.
std::string TaskCgroup(const std::string& name)
{
    return R"("_SYSTEMD_CGROUP":")" + std::string{unit_parent} + "/task_" + name + "\"";
}

// The arguments of a services read of alpha and pm.
std::vector<std::string> ServicesArgs(const std::string& lines)
{
    return {"_SYSTEMD_CGROUP=/system.slice/tepegoz.service/task_alpha",
            "_SYSTEMD_CGROUP=/system.slice/tepegoz.service/task_pm",
            "-n",
            lines,
            "--no-pager",
            "--all",
            "--quiet",
            "-o",
            "json",
            "--output-fields=MESSAGE,PRIORITY,_PID,_SYSTEMD_CGROUP"};
}

void ExpectProblem(const httplib::Result& result, int status, const std::string& outcome, const std::string& error)
{
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, status) << result->body;
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");
    EXPECT_TRUE(Holds(result->body, "\"outcome\":\"" + outcome + "\"")) << result->body;
    EXPECT_TRUE(Holds(result->body, error)) << result->body;
}

} // namespace

TEST(LogAreaTest, JournalOfAServiceHoldsItsEntriesAndTheNewestCursor)
{
    LogFixture fixture{};
    fixture.folder.Write("journal.txt", EntryLine("c1", "1700000000000000", R"("one")") +
                                            EntryLine("c2", "1700000001000000", "[27,91,49,109,116,119,111]"));
    ASSERT_TRUE(fixture.Started());

    const httplib::Result result =
        fixture.Get("/api/journal", {{"kind", "service"}, {"value", "alpha"}, {"lines", "20"}});
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    ASSERT_EQ(result->status, ok) << result->body;
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");

    const config_section::ConfigValue answer = Parsed(result->body);
    const config_section::ConfigValue& entries = Children(answer, "entries");
    ASSERT_EQ(entries.children.size(), 2U) << result->body;
    EXPECT_TRUE(Field(entries.children[0], "text").ends_with(" box app[10]: one")) << result->body;
    EXPECT_EQ(Field(entries.children[0], "cursor"), "c1");
    EXPECT_EQ(Field(entries.children[0], "pid"), "10");
    EXPECT_EQ(Field(entries.children[0], "timeUs"), "1700000000000000");
    EXPECT_TRUE(Field(entries.children[1], "text").ends_with(" box app[10]: \x1b[1mtwo")) << result->body;
    EXPECT_EQ(Field(entries.children[1], "cursor"), "c2");
    EXPECT_EQ(Field(answer, "cursor"), "c2");

    EXPECT_EQ(fixture.folder.Lines("args.txt"),
              (std::vector<std::string>{"_SYSTEMD_CGROUP=/system.slice/tepegoz.service/task_alpha", "-n", "20",
                                        "--no-pager", "--all", "--quiet", "-o", "json"}));
}

TEST(LogAreaTest, JournalAfterACursorAsksForTheEntriesAfterIt)
{
    LogFixture fixture{};
    fixture.folder.Write("journal.txt", EntryLine("c3", "1700000002000000", R"("three")"));
    ASSERT_TRUE(fixture.Started());

    const httplib::Result result = fixture.Get(
        "/api/journal", {{"kind", "pid"}, {"value", "1234"}, {"lines", "1000"}, {"cursor", "s=abc;i=1f"}});
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    ASSERT_EQ(result->status, ok) << result->body;
    EXPECT_EQ(Field(Parsed(result->body), "cursor"), "c3");
    EXPECT_EQ(fixture.folder.Lines("args.txt"),
              (std::vector<std::string>{"_PID=1234", "-n", "1000", "--no-pager", "--all", "--quiet", "-o", "json",
                                        "--after-cursor=s=abc;i=1f"}));
}

TEST(LogAreaTest, JournalWithoutNewEntriesKeepsTheCursorGiven)
{
    LogFixture fixture{};
    ASSERT_TRUE(fixture.Started());

    const httplib::Result result = fixture.Get("/api/journal", {{"kind", "manager"}, {"cursor", "c9"}});
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    ASSERT_EQ(result->status, ok) << result->body;
    EXPECT_EQ(result->body, "{\"entries\":[],\"cursor\":\"c9\"}");
    // Without lines, the journal server's default.
    EXPECT_EQ(fixture.folder.Lines("args.txt"),
              (std::vector<std::string>{"-u", "tepegoz.service", "-n", std::to_string(journal_server::default_lines),
                                        "--no-pager", "--all", "--quiet", "-o", "json", "--after-cursor=c9"}));
}

TEST(LogAreaTest, JournalEntriesReadBackAsJson)
{
    LogFixture fixture{};
    fixture.folder.Write("journal.txt", R"({"__CURSOR":"c1","MESSAGE":"q\"b\\s\tx\u001by é"})" "\n");
    ASSERT_TRUE(fixture.Started());

    const httplib::Result result = fixture.Get("/api/journal", {{"kind", "manager"}});
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    ASSERT_EQ(result->status, ok) << result->body;
    const config_section::ConfigValue answer = Parsed(result->body);
    const config_section::ConfigValue& entries = Children(answer, "entries");
    ASSERT_EQ(entries.children.size(), 1U) << result->body;
    EXPECT_EQ(Field(entries.children[0], "text"), "? unknown: q\"b\\s\tx\x1by \xC3\xA9");
    // An entry without a pid or a time has null for each.
    EXPECT_TRUE(Holds(result->body, "\"pid\":null,\"timeUs\":null")) << result->body;
}

TEST(LogAreaTest, JournalQueryThatCannotBeReadIsABadRequest)
{
    LogFixture fixture{};
    ASSERT_TRUE(fixture.Started());

    const std::vector<httplib::Params> queries{
        {},
        {{"kind", "everything"}},
        {{"kind", "service"}},
        {{"kind", "pid"}, {"value", "12a"}},
        {{"kind", "pid"}, {"value", "0"}},
        {{"kind", "pid"}, {"value", "-5"}},
        {{"kind", "manager"}, {"lines", "many"}},
        {{"kind", "manager"}, {"lines", "99999999999"}},
        {{"kind", "services"}},
        {{"kind", "services"}, {"value", ""}},
        {{"kind", "services"}, {"value", ","}},
        {{"kind", "services"}, {"value", ",alpha"}},
        {{"kind", "services"}, {"value", "alpha,"}},
        {{"kind", "services"}, {"value", "alpha,,pm"}},
        {{"kind", "services"}, {"value", "alpha"}, {"lines", "-1"}},
    };
    for (const httplib::Params& query : queries)
    {
        ExpectProblem(fixture.Get("/api/journal", query), bad_request, "badRequest", "\"error\":\"");
    }

    ExpectProblem(fixture.Get("/api/journal", {{"kind", "services"}, {"value", "alpha,,pm"}}), bad_request,
                  "badRequest", "names as value, separated by single commas");
    // None of them reached journalctl.
    EXPECT_FALSE(fixture.folder.Has("args.txt"));
}

TEST(LogAreaTest, ServicesJournalNamesEachEntrysServiceAndLeavesOutItsTextAndCursor)
{
    LogFixture fixture{};
    fixture.folder.Write("journal.txt",
                         ServicesLine("c1", "1764500000000000",
                                      R"("MESSAGE":"[INFO ] up","PRIORITY":"6","_PID":"12",)" + TaskCgroup("alpha")) +
                             ServicesLine("c2", "1764500000000001",
                                          R"("MESSAGE":"Started","PRIORITY":"5","_PID":"4242",)" + TaskCgroup("pm")) +
                             ServicesLine("c3", "1764500000000002",
                                          R"("MESSAGE":"q\"b","_SYSTEMD_CGROUP":"/system.slice/other.service")"));
    ASSERT_TRUE(fixture.Started());

    const httplib::Result result =
        fixture.Get("/api/journal", {{"kind", "services"}, {"value", "alpha,pm"}, {"lines", "20"}});
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    ASSERT_EQ(result->status, ok) << result->body;
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");
    EXPECT_EQ(result->body,
              R"({"entries":[)"
              R"({"service":"alpha","pid":12,"timeUs":1764500000000000,"priority":6,"message":"[INFO ] up"},)"
              R"({"service":"pm","pid":4242,"timeUs":1764500000000001,"priority":5,"message":"Started"},)"
              R"({"service":null,"pid":null,"timeUs":1764500000000002,"priority":null,"message":"q\"b"}],)"
              R"("cursor":"c3","full":false})");
    EXPECT_EQ(fixture.folder.Lines("args.txt"), ServicesArgs("20"));
}

TEST(LogAreaTest, ServicesJournalIsFullWhenItHoldsTheLinesAsked)
{
    LogFixture fixture{};
    const std::string first = ServicesLine("c1", "1764500000000000", R"("MESSAGE":"one",)" + TaskCgroup("alpha"));
    const std::string second = ServicesLine("c2", "1764500000000001", R"("MESSAGE":"two",)" + TaskCgroup("pm"));
    fixture.folder.Write("journal.txt", first + second);
    ASSERT_TRUE(fixture.Started());

    const auto fullFor = [&fixture](const std::string& lines)
    {
        const httplib::Result result =
            fixture.Get("/api/journal", {{"kind", "services"}, {"value", "alpha,pm"}, {"lines", lines}});
        EXPECT_TRUE(result && result->status == ok) << lines;
        return result ? Field(Parsed(result->body), "full") : std::string{missing};
    };

    EXPECT_EQ(fullFor("2"), "true");
    EXPECT_EQ(fullFor("3"), "false");

    // The line count is clamped as the journal server clamps it: 0 asks for 1, and more than 10,000 for 10,000.
    fixture.folder.Write("journal.txt", first);
    EXPECT_EQ(fullFor("0"), "true");
    EXPECT_EQ(fixture.folder.Lines("args.txt"), ServicesArgs("1"));
    EXPECT_EQ(fullFor("50000"), "false");
    EXPECT_EQ(fixture.folder.Lines("args.txt"), ServicesArgs(std::to_string(journal_server::max_services_lines)));
}

TEST(LogAreaTest, ServicesJournalWithoutNewEntriesKeepsTheCursorGiven)
{
    LogFixture fixture{};
    ASSERT_TRUE(fixture.Started());

    const httplib::Result result =
        fixture.Get("/api/journal", {{"kind", "services"}, {"value", "alpha,pm"}, {"cursor", "c9"}});
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    ASSERT_EQ(result->status, ok) << result->body;
    EXPECT_EQ(result->body, "{\"entries\":[],\"cursor\":\"c9\",\"full\":false}");
    // Without lines, the journal server's default.
    std::vector<std::string> args = ServicesArgs(std::to_string(journal_server::default_lines));
    args.push_back("--after-cursor=c9");
    EXPECT_EQ(fixture.folder.Lines("args.txt"), args);
}

TEST(LogAreaTest, ServicesTheJournalServerRefusesAreABadGateway)
{
    LogFixture fixture{};
    ASSERT_TRUE(fixture.Started());
    ExpectProblem(fixture.Get("/api/journal", {{"kind", "services"}, {"value", "alpha,a/b"}}), bad_gateway, "refused",
                  journal_server::Describe(journal_server::RequestCode::BadService));

    std::string many{"s0"};
    for (std::size_t i = 1; i <= journal_server::max_services; ++i)
    {
        many += ",s" + std::to_string(i);
    }
    ExpectProblem(fixture.Get("/api/journal", {{"kind", "services"}, {"value", many}}), bad_gateway, "refused",
                  journal_server::Describe(journal_server::RequestCode::TooManyServices));
}

TEST(LogAreaTest, ReadingLogsNeedsNoNameAndRecordsNothing)
{
    LogFixture fixture{};
    ASSERT_TRUE(fixture.Started());

    for (const std::string& path : {"/api/unit-status", "/api/members"})
    {
        const httplib::Result result = fixture.Get(path);
        ASSERT_TRUE(result) << path << ": " << httplib::to_string(result.error());
        EXPECT_EQ(result->status, ok) << path << ": " << result->body;
    }
    const httplib::Result journal = fixture.Get("/api/journal", {{"kind", "manager"}});
    ASSERT_TRUE(journal) << httplib::to_string(journal.error());
    EXPECT_EQ(journal->status, ok) << journal->body;

    const httplib::Result actions = fixture.Get("/api/actions");
    ASSERT_TRUE(actions) << httplib::to_string(actions.error());
    EXPECT_EQ(actions->body, "{\"actions\":[]}");
}

TEST(LogAreaTest, RefusedReadIsABadGatewayWithTheServersReason)
{
    LogFixture fixture{};
    ASSERT_TRUE(fixture.Started());
    ExpectProblem(fixture.Get("/api/journal", {{"kind", "service"}, {"value", "a/b"}}), bad_gateway, "refused",
                  journal_server::Describe(journal_server::RequestCode::BadService));
}

TEST(LogAreaTest, UnitStatusHoldsWhatSystemctlPrinted)
{
    LogFixture fixture{};
    ASSERT_TRUE(fixture.Started());
    const httplib::Result result = fixture.Get("/api/unit-status");
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    ASSERT_EQ(result->status, ok) << result->body;
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");
    EXPECT_EQ(Field(Parsed(result->body), "text"), "Active: active (running)\n") << result->body;
}

TEST(LogAreaTest, UnitStatusOutsideAUnitIsRefused)
{
    LogFixture fixture{OutsideUnit()};
    ASSERT_TRUE(fixture.Started());
    ExpectProblem(fixture.Get("/api/unit-status"), bad_gateway, "refused",
                  journal_server::Describe(journal_server::RequestCode::NoUnit));
}

TEST(LogAreaTest, MembersHoldEachCgroupAndItsProcesses)
{
    LogFixture fixture{};
    ASSERT_TRUE(fixture.Started());
    const httplib::Result result = fixture.Get("/api/members");
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    ASSERT_EQ(result->status, ok) << result->body;
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");

    const config_section::ConfigValue answer = Parsed(result->body);
    const config_section::ConfigValue& cgroups = Children(answer, "cgroups");
    ASSERT_EQ(cgroups.children.size(), 2U) << result->body;
    EXPECT_EQ(Field(cgroups.children[0], "name"), "alpha");
    const config_section::ConfigValue& alpha = Children(cgroups.children[0], "processes");
    ASSERT_EQ(alpha.children.size(), 2U) << result->body;
    EXPECT_EQ(Field(alpha.children[0], "pid"), "10");
    EXPECT_EQ(Field(alpha.children[0], "comm"), "python3");
    EXPECT_EQ(Field(alpha.children[0], "rssBytes"), "2097152");
    EXPECT_EQ(Field(alpha.children[0], "rss"), "2.0 MB");
    EXPECT_EQ(Field(alpha.children[0], "cmdline"), "python3 /opt/main.py");
    // The process that has gone keeps its pid, with no memory and empty texts.
    EXPECT_EQ(Field(alpha.children[1], "pid"), "20");
    EXPECT_EQ(Field(alpha.children[1], "comm"), "");
    EXPECT_TRUE(Holds(result->body, "\"rssBytes\":0,\"rss\":null")) << result->body;
    EXPECT_EQ(Field(cgroups.children[1], "name"), "beta");
    EXPECT_TRUE(Holds(result->body, "{\"name\":\"beta\",\"processes\":[]}")) << result->body;
}

TEST(LogAreaTest, MembersWithoutTheManagersCgroupFolderAreRefused)
{
    LogFixture fixture{};
    std::error_code ignored{};
    std::filesystem::remove_all(fixture.folder.path / "cgroup", ignored);
    ASSERT_TRUE(fixture.Started());
    ExpectProblem(fixture.Get("/api/members"), bad_gateway, "refused", "cannot read the manager's cgroup folder");
}

TEST(LogAreaTest, JournalServerThatDoesNotAnswerIsAGatewayTimeout)
{
    web_gateway::WebGateway gateway{JournalSettings(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ExpectProblem(Ask(gateway.Port(), "/api/journal", {{"kind", "manager"}}), gateway_timeout, "noAnswer",
                  "does not answer");
    ExpectProblem(Ask(gateway.Port(), "/api/unit-status"), gateway_timeout, "noAnswer", "does not answer");
    ExpectProblem(Ask(gateway.Port(), "/api/members"), gateway_timeout, "noAnswer", "does not answer");
}

TEST(LogAreaTest, AnswerThatIsNotAJournalServersIsABadGateway)
{
    const OddServer odd{};
    web_gateway::WebGateway gateway{JournalSettings(odd.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ExpectProblem(Ask(gateway.Port(), "/api/members"), bad_gateway, "badReply", "Something other than");
}

TEST(LogAreaTest, JournalEndpointThatCannotBeUsedIsAnInternalError)
{
    web_gateway::WebGateway gateway{JournalSettings("not an endpoint")};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ExpectProblem(Ask(gateway.Port(), "/api/unit-status"), internal_error, "badEndpoint", "cannot be used");
}

TEST(LogAreaTest, PageHasTheLogsView)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);

    const httplib::Result page = Ask(gateway.Port(), "/");
    ASSERT_TRUE(page) << httplib::to_string(page.error());
    EXPECT_TRUE(Holds(page->body, "<script src=\"logs.js\"></script>"));
    EXPECT_TRUE(Holds(page->body, "<link rel=\"stylesheet\" href=\"logs.css\">"));

    const httplib::Result script = Ask(gateway.Port(), "/logs.js");
    ASSERT_TRUE(script) << httplib::to_string(script.error());
    EXPECT_EQ(script->status, ok);
    EXPECT_EQ(script->get_header_value("Content-Type"), "text/javascript; charset=utf-8");
    EXPECT_TRUE(Holds(script->body, "api/journal?kind="));

    const httplib::Result style = Ask(gateway.Port(), "/logs.css");
    ASSERT_TRUE(style) << httplib::to_string(style.error());
    EXPECT_EQ(style->status, ok);
    EXPECT_EQ(style->get_header_value("Content-Type"), "text/css; charset=utf-8");
}
