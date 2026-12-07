#include <gtest/gtest.h>

#include "JournalClient.hpp"
#include "JournalServer.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <zmq.hpp>
#include <zmq_addon.hpp>

namespace
{

constexpr std::chrono::milliseconds short_timeout{300};
constexpr std::chrono::milliseconds stand_in_poll{10};
const std::string unit_parent = "/system.slice/tepegoz.service";
const journal_server::ManagerIdentity unit_identity = journal_server::IdentityFromCgroup(unit_parent, 4242);
const std::string fake_members = "cgroup\talpha\n"
                                 "pid\talpha\t10\t2097152\tpython3\tpython3 /opt/main.py\n"
                                 "pid\talpha\t20\t0\t\t\n"
                                 "cgroup\tbeta\n";
const std::string replacement = "\xEF\xBF\xBD";

// TZ for one test, put back after it.
class ZoneScope
{
public:
    explicit ZoneScope(const char* zone)
    {
        const char* old = std::getenv("TZ");
        hadZone = old != nullptr;
        previous = hadZone ? old : "";
        ::setenv("TZ", zone, 1);
        ::tzset();
    }

    ~ZoneScope()
    {
        if (hadZone)
        {
            ::setenv("TZ", previous.c_str(), 1);
        }
        else
        {
            ::unsetenv("TZ");
        }

        ::tzset();
    }

    ZoneScope(const ZoneScope&) = delete;
    ZoneScope& operator=(const ZoneScope&) = delete;

private:
    bool hadZone = false;
    std::string previous;
};

// A folder of stand-in programs and files, removed with the test.
class ScriptFolder
{
public:
    ScriptFolder()
    {
        char pattern[] = "/tmp/journal_client_test_XXXXXX";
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

    std::string Read(const std::string& name) const
    {
        std::ifstream file{path / name};
        return std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    }

    std::filesystem::path path;
};

// What the stand-in sends for one request, and after how long; no frames for no answer.
struct StandInAnswer
{
    std::vector<std::string> frames;
    std::chrono::milliseconds delay{0};
};

using AnswerRule = std::function<StandInAnswer(std::size_t index, const std::vector<std::string>& request)>;

// A stand-in journal server: a ROUTER that reads every request and answers it as its rule says, late or not at all.
class StandInServer
{
public:
    explicit StandInServer(AnswerRule rule)
        : rule{std::move(rule)}
    {
        router.set(zmq::sockopt::linger, 0);
        router.bind("tcp://127.0.0.1:*");
        endpoint = router.get(zmq::sockopt::last_endpoint);
        thread = std::thread{[this] { Run(); }};
    }

    ~StandInServer()
    {
        running = false;
        thread.join();
    }

    // Neither copied nor moved: its thread holds this.
    StandInServer(const StandInServer&) = delete;
    StandInServer& operator=(const StandInServer&) = delete;
    StandInServer(StandInServer&&) = delete;
    StandInServer& operator=(StandInServer&&) = delete;

    std::vector<std::vector<std::string>> Received() const
    {
        const std::lock_guard<std::mutex> lock{mutex};
        return received;
    }

    std::size_t Sent() const
    {
        return sent;
    }

    std::string endpoint;

private:
    struct Pending
    {
        std::string identity;
        std::vector<std::string> frames;
        std::chrono::steady_clock::time_point due;
    };

    void Run()
    {
        std::vector<Pending> pending{};
        while (running)
        {
            zmq::pollitem_t items[] = {{router.handle(), 0, ZMQ_POLLIN, 0}};
            zmq::poll(items, 1, stand_in_poll);
            std::vector<zmq::message_t> frames{};
            if ((items[0].revents & ZMQ_POLLIN) != 0 &&
                zmq::recv_multipart(router, std::back_inserter(frames), zmq::recv_flags::dontwait).has_value() &&
                frames.size() >= 2)
            {
                // The ROUTER puts the client's identity first, and a REQ client an empty frame after it.
                std::vector<std::string> request{};
                for (std::size_t i = 2; i < frames.size(); ++i)
                {
                    request.push_back(frames[i].to_string());
                }

                std::size_t index = 0;
                {
                    const std::lock_guard<std::mutex> lock{mutex};
                    index = received.size();
                    received.push_back(request);
                }

                StandInAnswer answer = rule(index, request);
                if (!answer.frames.empty())
                {
                    pending.push_back(Pending{frames[0].to_string(), std::move(answer.frames),
                                              std::chrono::steady_clock::now() + answer.delay});
                }
            }

            SendDue(pending);
        }
    }

    void SendDue(std::vector<Pending>& pending)
    {
        const auto now = std::chrono::steady_clock::now();
        for (auto item = pending.begin(); item != pending.end();)
        {
            if (item->due > now)
            {
                ++item;
                continue;
            }

            router.send(zmq::buffer(item->identity), zmq::send_flags::sndmore);
            router.send(zmq::message_t{}, zmq::send_flags::sndmore);
            for (std::size_t i = 0; i < item->frames.size(); ++i)
            {
                const bool last = i + 1 == item->frames.size();
                router.send(zmq::buffer(item->frames[i]), last ? zmq::send_flags::none : zmq::send_flags::sndmore);
            }

            ++sent;
            item = pending.erase(item);
        }
    }

    AnswerRule rule;
    zmq::context_t context{1};
    zmq::socket_t router{context, zmq::socket_type::router};
    std::atomic<bool> running{true};
    std::atomic<std::size_t> sent{0};
    mutable std::mutex mutex;
    std::vector<std::vector<std::string>> received;
    std::thread thread;
};

journal_server::JournalServer Started(const std::string& journalctl, const std::string& systemctl,
                                      journal_server::SystemPaths paths = {})
{
    journal_server::JournalServer server{"tcp://127.0.0.1:*", unit_identity, journalctl, systemctl, std::move(paths)};
    std::string error{};
    EXPECT_EQ(server.Start(error), journal_server::StartCode::Ok) << error;
    return server;
}

// The cgroups and /proc of a manager in tepegoz.service, inside the test's folder: alpha runs pid 10 and
// pid 20, which has gone; beta's cgroup is empty.
journal_server::SystemPaths FakeSystem(const ScriptFolder& folder)
{
    folder.Write("cgroup" + unit_parent + "/task_pm/cgroup.procs", "4242\n");
    folder.Write("cgroup" + unit_parent + "/task_alpha/cgroup.procs", "20\n10\n");
    folder.Write("cgroup" + unit_parent + "/task_beta/cgroup.procs", "");
    folder.Write("proc/10/comm", "python3\n");
    folder.Write("proc/10/status", "Name:\tpython3\nVmRSS:\t    2048 kB\n");
    folder.Write("proc/10/cmdline", std::string{"python3"} + '\0' + "/opt/main.py" + '\0');
    journal_server::SystemPaths paths{};
    paths.cgroupRoot = folder.path / "cgroup";
    paths.procRoot = folder.path / "proc";
    return paths;
}

journal_server::JournalRequest Request(journal_server::TargetKind kind, std::string value, int lines,
                                       std::string afterCursor)
{
    journal_server::JournalRequest request{};
    request.kind = kind;
    request.value = std::move(value);
    request.lines = lines;
    request.afterCursor = std::move(afterCursor);
    return request;
}

std::vector<std::string> Lines(const std::string& text)
{
    std::vector<std::string> lines{};
    std::istringstream stream{text};
    for (std::string line{}; std::getline(stream, line);)
    {
        lines.push_back(line);
    }

    return lines;
}

journal_client::JournalEntry OnlyEntry(const std::string& line)
{
    const std::vector<journal_client::JournalEntry> entries = journal_client::ParseJournalJson(line);
    EXPECT_EQ(entries.size(), 1U) << line;
    return entries.empty() ? journal_client::JournalEntry{} : entries.front();
}

std::string MessageOf(const std::string& line)
{
    return OnlyEntry(line).message;
}

// A line of journalctl -o json with the fields Python's display needs, and @p message as MESSAGE's JSON.
std::string EntryLine(const std::string& message)
{
    return R"({"__CURSOR":"s=1;i=2","__REALTIME_TIMESTAMP":"1700000000123456","_HOSTNAME":"box",)"
           R"("SYSLOG_IDENTIFIER":"app","_COMM":"python3","_PID":"42","MESSAGE":)" +
           message + "}";
}

void ExpectSameCgroups(const std::vector<journal_server::ServiceCgroup>& actual,
                       const std::vector<journal_server::ServiceCgroup>& expected)
{
    ASSERT_EQ(actual.size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        EXPECT_EQ(actual[i].name, expected[i].name);
        ASSERT_EQ(actual[i].members.size(), expected[i].members.size()) << expected[i].name;
        for (std::size_t j = 0; j < expected[i].members.size(); ++j)
        {
            EXPECT_EQ(actual[i].members[j].pid, expected[i].members[j].pid);
            EXPECT_EQ(actual[i].members[j].comm, expected[i].members[j].comm);
            EXPECT_EQ(actual[i].members[j].rssBytes, expected[i].members[j].rssBytes);
            EXPECT_EQ(actual[i].members[j].cmdline, expected[i].members[j].cmdline);
        }
    }
}

journal_server::CgroupMember Member(int pid, std::string comm, std::uint64_t rssBytes, std::string cmdline)
{
    journal_server::CgroupMember member{};
    member.pid = pid;
    member.comm = std::move(comm);
    member.rssBytes = rssBytes;
    member.cmdline = std::move(cmdline);
    return member;
}

journal_server::ServiceCgroup Cgroup(std::string name, std::vector<journal_server::CgroupMember> members)
{
    journal_server::ServiceCgroup cgroup{};
    cgroup.name = std::move(name);
    cgroup.members = std::move(members);
    return cgroup;
}

} // namespace

TEST(JournalClientTest, ParsesEntryFields)
{
    const ZoneScope zone{"UTC0"};
    const journal_client::JournalEntry entry = OnlyEntry(EntryLine(R"("hello world")") + "\n");
    EXPECT_EQ(entry.pid, 42);
    EXPECT_EQ(entry.message, "hello world");
    EXPECT_EQ(entry.cursor, "s=1;i=2");
    EXPECT_EQ(entry.realtimeUs, 1700000000123456);
    EXPECT_EQ(entry.text, "2023-11-14T22:13:20 box app[42]: hello world");
}

TEST(JournalClientTest, TextShowsLocalTime)
{
    const ZoneScope zone{"EST5"};
    EXPECT_EQ(OnlyEntry(EntryLine(R"("m")")).text, "2023-11-14T17:13:20 box app[42]: m");
}

TEST(JournalClientTest, TimeBefore1970TakesEarlierSecond)
{
    const ZoneScope zone{"UTC0"};
    EXPECT_EQ(OnlyEntry(R"({"__REALTIME_TIMESTAMP":"-1","MESSAGE":"m"})").text, "1969-12-31T23:59:59 unknown: m");
}

TEST(JournalClientTest, SpacedJsonReadsAsCompact)
{
    const ZoneScope zone{"UTC0"};
    const journal_client::JournalEntry entry = OnlyEntry(
        R"({ "__CURSOR" : "c", "__REALTIME_TIMESTAMP" : "1700000000000000", "_PID" : "7", "_COMM" : "sh", "MESSAGE" : "m" })");
    EXPECT_EQ(entry.text, "2023-11-14T22:13:20 sh[7]: m");
    EXPECT_EQ(entry.cursor, "c");
}

TEST(JournalClientTest, MissingFieldsAreLeftOutAsPythonDoes)
{
    const journal_client::JournalEntry entry = OnlyEntry(R"({"MESSAGE":"m"})");
    EXPECT_FALSE(entry.pid.has_value());
    EXPECT_EQ(entry.cursor, "");
    EXPECT_EQ(entry.realtimeUs, 0);
    EXPECT_EQ(entry.text, "? unknown: m");
}

TEST(JournalClientTest, BadTimestampShowsQuestionMark)
{
    const journal_client::JournalEntry entry = OnlyEntry(R"({"__REALTIME_TIMESTAMP":"soon","_COMM":"sh","MESSAGE":"m"})");
    EXPECT_EQ(entry.realtimeUs, 0);
    EXPECT_EQ(entry.text, "? sh: m");
}

TEST(JournalClientTest, IdentifierFallsBackToComm)
{
    const ZoneScope zone{"UTC0"};
    EXPECT_EQ(OnlyEntry(R"({"__REALTIME_TIMESTAMP":"0","SYSLOG_IDENTIFIER":"","_COMM":"python3","MESSAGE":"m"})").text,
              "1970-01-01T00:00:00 python3: m");
    // Python strips the identifier after choosing it, so one of blanks shows as nothing.
    EXPECT_EQ(OnlyEntry(R"({"__REALTIME_TIMESTAMP":"0","SYSLOG_IDENTIFIER":"  ","_COMM":"python3","MESSAGE":"m"})").text,
              "1970-01-01T00:00:00 : m");
    EXPECT_EQ(OnlyEntry(R"({"__REALTIME_TIMESTAMP":"0","_HOSTNAME":" box ","_COMM":" sh ","MESSAGE":"m"})").text,
              "1970-01-01T00:00:00 box sh: m");
}

TEST(JournalClientTest, PidThatIsNoNumberIsLeftOut)
{
    EXPECT_FALSE(OnlyEntry(R"({"_PID":"abc","MESSAGE":"m"})").pid.has_value());
    EXPECT_FALSE(OnlyEntry(R"({"_PID":"","MESSAGE":"m"})").pid.has_value());
    EXPECT_FALSE(OnlyEntry(R"({"_PID":null,"MESSAGE":"m"})").pid.has_value());
    EXPECT_FALSE(OnlyEntry(R"({"_PID":["1","2"],"MESSAGE":"m"})").pid.has_value());
    EXPECT_EQ(OnlyEntry(R"({"_PID":" 7 ","MESSAGE":"m"})").pid, 7);
    EXPECT_EQ(OnlyEntry(R"({"_PID":7,"MESSAGE":"m"})").pid, 7);
}

TEST(JournalClientTest, NullMessageIsEmpty)
{
    const ZoneScope zone{"UTC0"};
    const journal_client::JournalEntry entry = OnlyEntry(EntryLine("null"));
    EXPECT_EQ(entry.message, "");
    EXPECT_EQ(entry.text, "2023-11-14T22:13:20 box app[42]: ");
}

TEST(JournalClientTest, ByteMessageIsDecodedAsUtf8)
{
    EXPECT_EQ(MessageOf(EntryLine("[27,91,51,49,109,104,105,27,91,48,109]")), "\x1b[31mhi\x1b[0m");
    EXPECT_EQ(MessageOf(EntryLine("[240,159,152,128]")), "\xF0\x9F\x98\x80");
    EXPECT_EQ(MessageOf(EntryLine("[ 104, 105 ]")), "hi");
}

TEST(JournalClientTest, InvalidBytesBecomeReplacementCharacters)
{
    // As Python's bytes.decode("utf-8", errors="replace"): one U+FFFD for each longest start of a sequence.
    EXPECT_EQ(MessageOf(EntryLine("[104,255,105]")), "h" + replacement + "i");
    EXPECT_EQ(MessageOf(EntryLine("[104,226,130]")), "h" + replacement);
    EXPECT_EQ(MessageOf(EntryLine("[237,160,128]")), replacement + replacement + replacement);
    EXPECT_EQ(MessageOf(EntryLine("[192,128]")), replacement + replacement);
    EXPECT_EQ(MessageOf(EntryLine("[226,40,161]")), replacement + "(" + replacement);
    EXPECT_EQ(MessageOf(EntryLine("[244,144,128,128]")), replacement + replacement + replacement + replacement);
}

TEST(JournalClientTest, OtherMessagesShowAsPythonWritesThem)
{
    EXPECT_EQ(MessageOf(EntryLine(R"(["first","it's"])")), R"(['first', "it's"])");
    // Python's int() reads a text of digits, so a list of them is taken for bytes.
    EXPECT_EQ(MessageOf(EntryLine(R"(["65","66"])")), "AB");
    EXPECT_EQ(MessageOf(EntryLine(R"([[104],105])")), "[[104], 105]");
    EXPECT_EQ(MessageOf(EntryLine("5")), "5");
    EXPECT_EQ(MessageOf(EntryLine("true")), "True");
    EXPECT_EQ(MessageOf(EntryLine(R"("")")), "");
}

TEST(JournalClientTest, EscapesAreDecoded)
{
    EXPECT_EQ(MessageOf(EntryLine(R"("a\u001bb\u001Bc")")), "a\x1b"
                                                              "b\x1b"
                                                              "c");
    EXPECT_EQ(MessageOf(EntryLine(R"("q\"b\\t\tn\nr\rb\bf\fs\/")")), "q\"b\\t\tn\nr\rb\bf\fs/");
    const std::string u = "\\u";
    EXPECT_EQ(MessageOf(EntryLine("\"" + u + "00e9" + u + "20AC" + u + "0000z\"")),
              std::string{"\xC3\xA9\xE2\x82\xAC"} + '\0' + "z");
    // A character beyond U+FFFF as two UTF-16 halves, as JSON writes it. A half alone becomes U+FFFD.
    EXPECT_EQ(MessageOf(EntryLine("\"" + u + "d83d" + u + "de00\"")), "\xF0\x9F\x98\x80");
    EXPECT_EQ(MessageOf(EntryLine("\"a" + u + "d83db" + u + "de00\"")), "a" + replacement + "b" + replacement);
    // An escaped backslash before u starts no escape.
    EXPECT_EQ(MessageOf(EntryLine("\"\\" + u + "d83d\"")), std::string{'\\'} + "ud83d");
}

TEST(JournalClientTest, RawUtf8AndControlBytesAreKept)
{
    EXPECT_EQ(MessageOf(EntryLine("\"\xC3\xA9\xF0\x9F\x98\x80\"")), "\xC3\xA9\xF0\x9F\x98\x80");
    EXPECT_EQ(MessageOf(EntryLine("\"a\x7F"
                                  "b\xC2\x85"
                                  "c\"")),
              "a\x7F"
              "b\xC2\x85"
              "c");
}

TEST(JournalClientTest, InvalidUtf8InLineIsReplaced)
{
    // Python decodes the whole reply with errors="replace" before it reads the JSON.
    EXPECT_EQ(MessageOf(EntryLine("\"a\xFF"
                                  "b\"")),
              "a" + replacement + "b");
}

TEST(JournalClientTest, VeryLongLinesAreRead)
{
    const std::string text(1024 * 1024, 'x');
    EXPECT_EQ(MessageOf(EntryLine("\"" + text + R"(\t\"\\\u001b")")), text + "\t\"\\\x1b");

    std::string bytes = "[";
    for (int i = 0; i < 65536; ++i)
    {
        bytes += i == 0 ? "" : ",";
        bytes += std::to_string(97 + i % 26);
    }

    const std::string message = MessageOf(EntryLine(bytes + "]"));
    ASSERT_EQ(message.size(), 65536U);
    EXPECT_EQ(message.substr(0, 3), "abc");
}

TEST(JournalClientTest, LinesThatAreNotObjectsAreSkipped)
{
    const std::string text = "\n"
                             "-- No entries --\n"
                             "[1,2]\n"
                             "\"text\"\n"
                             R"({"MESSAGE":"one"})"
                             "\n"
                             R"({"MESSAGE": broken)"
                             "\n"
                             R"({"MESSAGE":"cut)"
                             "\n"
                             "  "
                             R"({"MESSAGE":"two"})"
                             "\r\n"
                             "{}";
    const std::vector<journal_client::JournalEntry> entries = journal_client::ParseJournalJson(text);
    ASSERT_EQ(entries.size(), 3U);
    EXPECT_EQ(entries[0].message, "one");
    EXPECT_EQ(entries[1].message, "two");
    EXPECT_EQ(entries[2].message, "");
    EXPECT_TRUE(journal_client::ParseJournalJson("").empty());
}

TEST(JournalClientTest, ParsesPriorityAndCgroup)
{
    const journal_client::JournalEntry entry = OnlyEntry(
        R"({"__CURSOR":"c","PRIORITY":"3","_SYSTEMD_CGROUP":"/system.slice/tepegoz.service/task_alpha","MESSAGE":"m"})");
    EXPECT_EQ(entry.priority, 3);
    EXPECT_EQ(entry.cgroup, "/system.slice/tepegoz.service/task_alpha");

    const journal_client::JournalEntry bare = OnlyEntry(R"({"MESSAGE":"m"})");
    EXPECT_FALSE(bare.priority.has_value());
    EXPECT_EQ(bare.cgroup, "");
}

TEST(JournalClientTest, PriorityOutsideSyslogsIsLeftOut)
{
    for (const std::string priority : {R"("8")", R"("-1")", R"("x")", R"("")", "null", R"(["6"])"})
    {
        EXPECT_FALSE(OnlyEntry(R"({"PRIORITY":)" + priority + R"(,"MESSAGE":"m"})").priority.has_value()) << priority;
    }

    EXPECT_EQ(OnlyEntry(R"({"PRIORITY":"0","MESSAGE":"m"})").priority, 0);
    EXPECT_EQ(OnlyEntry(R"({"PRIORITY":" 6 ","MESSAGE":"m"})").priority, 6);
    EXPECT_EQ(OnlyEntry(R"({"PRIORITY":7,"MESSAGE":"m"})").priority, 7);
}

TEST(JournalClientTest, ServiceIsTheTaskInTheCgroupsLastComponent)
{
    EXPECT_EQ(journal_client::ServiceOfCgroup("/system.slice/tepegoz.service/task_alpha"), "alpha");
    EXPECT_EQ(journal_client::ServiceOfCgroup("/system.slice/tepegoz.service/task_pm"), "pm");
    EXPECT_EQ(journal_client::ServiceOfCgroup("/task_sensor_fusion"), "sensor_fusion");
    for (const std::string cgroup : {"", "/", "/system.slice/tepegoz.service", "/system.slice/tepegoz.service/task_",
                                     "/system.slice/tepegoz.service/task_alpha/", "/a/task_alpha/worker", "/a/mytask_b",
                                     "/a/Task_b"})
    {
        EXPECT_FALSE(journal_client::ServiceOfCgroup(cgroup).has_value()) << cgroup;
    }
}

TEST(JournalClientTest, ParsesMembersPayload)
{
    ExpectSameCgroups(journal_client::ParseMembers(fake_members),
                      {Cgroup("alpha", {Member(10, "python3", 2097152, "python3 /opt/main.py"), Member(20, "", 0, "")}),
                       Cgroup("beta", {})});
    EXPECT_TRUE(journal_client::ParseMembers("").empty());
}

TEST(JournalClientTest, MembersLinesOfOtherShapesAreSkipped)
{
    const std::string payload = "cgroup\talpha\n"
                                "pid\talpha\tx\t0\tc\td\n"
                                "pid\talpha\t1\t0\tc\n"
                                "pid\talpha\t2\t-1\tc\td\n"
                                "other\tline\n"
                                "cgroup\n"
                                "\n"
                                "pid\tdelta\t7\t0\tc\td\textra\n";
    ExpectSameCgroups(journal_client::ParseMembers(payload),
                      {Cgroup("alpha", {}), Cgroup("delta", {Member(7, "c", 0, "d")})});
}

TEST(JournalClientTest, MembersRoundTripThroughFormat)
{
    const std::vector<journal_server::ServiceCgroup> cgroups{
        Cgroup("alpha", {Member(10, "python3", 4096, "python3 /opt/main.py --name 'a b'"), Member(11, "", 0, "")}),
        Cgroup("beta", {}),
        Cgroup("gamma", {Member(12, "sh", 1, "sh -c exit"), Member(2147483647, "big", 1ULL << 40, "big")}),
    };
    ExpectSameCgroups(journal_client::ParseMembers(journal_server::FormatServiceCgroups(cgroups)), cgroups);
}

TEST(JournalClientTest, AsksVersion)
{
    journal_server::JournalServer server = Started("journalctl", "systemctl");
    const journal_client::JournalClient client{server.BoundEndpoint()};
    std::string out{};
    EXPECT_EQ(client.ReadVersion(out), journal_client::AnswerCode::Ok);
    EXPECT_EQ(out, std::to_string(journal_server::protocol_version));
}

TEST(JournalClientTest, ReadsNewestJournalEntries)
{
    const ScriptFolder folder{};
    const std::string journalctl = folder.Add("journalctl",
        "printf '%s\\n' \"$@\" > \"$(dirname \"$0\")/args.txt\"\n"
        "cat <<'EOF'\n"
        R"({"__CURSOR":"c1","__REALTIME_TIMESTAMP":"1700000000000000","_PID":"10","MESSAGE":"one\tbig \"step\""})"
        "\n"
        R"({"__CURSOR":"c2","__REALTIME_TIMESTAMP":"1700000001000000","_PID":"10","MESSAGE":[27,91,49,109,116,119,111]})"
        "\n"
        "EOF\n");
    journal_server::JournalServer server = Started(journalctl, "systemctl");
    const journal_client::JournalClient client{server.BoundEndpoint()};

    std::string out{};
    ASSERT_EQ(client.ReadJournal(Request(journal_server::TargetKind::Service, "alpha", 20, ""), out),
              journal_client::AnswerCode::Ok)
        << out;
    const std::vector<journal_client::JournalEntry> entries = journal_client::ParseJournalJson(out);
    ASSERT_EQ(entries.size(), 2U);
    EXPECT_EQ(entries[0].message, "one\tbig \"step\"");
    EXPECT_EQ(entries[1].message, "\x1b[1mtwo");
    EXPECT_EQ(entries[1].cursor, "c2");
    EXPECT_EQ(entries[1].realtimeUs, 1700000001000000);
    EXPECT_EQ(Lines(folder.Read("args.txt")),
              (std::vector<std::string>{"_SYSTEMD_CGROUP=/system.slice/tepegoz.service/task_alpha", "-n", "20",
                                        "--no-pager", "--all", "--quiet", "-o", "json"}));
}

TEST(JournalClientTest, ReadsJournalAfterCursor)
{
    const ScriptFolder folder{};
    const std::string journalctl = folder.Add("journalctl",
        "printf '%s\\n' \"$@\" > \"$(dirname \"$0\")/args.txt\"\n"
        "echo '{\"__CURSOR\":\"c3\",\"MESSAGE\":\"three\"}'\n");
    journal_server::JournalServer server = Started(journalctl, "systemctl");
    const journal_client::JournalClient client{server.BoundEndpoint()};

    std::string out{};
    ASSERT_EQ(client.ReadJournal(Request(journal_server::TargetKind::Pid, "1234", 1000, "s=abc;i=1f"), out),
              journal_client::AnswerCode::Ok)
        << out;
    const std::vector<journal_client::JournalEntry> entries = journal_client::ParseJournalJson(out);
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_EQ(entries[0].cursor, "c3");
    EXPECT_EQ(Lines(folder.Read("args.txt")),
              (std::vector<std::string>{"_PID=1234", "-n", "1000", "--no-pager", "--all", "--quiet", "-o", "json",
                                        "--after-cursor=s=abc;i=1f"}));
}

TEST(JournalClientTest, ReadsServicesJournal)
{
    const ScriptFolder folder{};
    const std::string journalctl = folder.Add("journalctl",
        "printf '%s\\n' \"$@\" > \"$(dirname \"$0\")/args.txt\"\n"
        "cat <<'EOF'\n"
        R"({"__CURSOR":"c1","__REALTIME_TIMESTAMP":"1764500000000000","_BOOT_ID":"b","MESSAGE":"[INFO ] up",)"
        R"("PRIORITY":"6","_PID":"10","_SYSTEMD_CGROUP":"/system.slice/tepegoz.service/task_alpha"})"
        "\n"
        R"({"__CURSOR":"c2","__REALTIME_TIMESTAMP":"1764500000000001","_BOOT_ID":"b","MESSAGE":"Started",)"
        R"("PRIORITY":"5","_PID":"4242","_SYSTEMD_CGROUP":"/system.slice/tepegoz.service/task_pm"})"
        "\n"
        "EOF\n");
    journal_server::JournalServer server = Started(journalctl, "systemctl");
    const journal_client::JournalClient client{server.BoundEndpoint()};

    std::string out{};
    ASSERT_EQ(client.ReadJournal(Request(journal_server::TargetKind::Services, "alpha,pm", 20000, "c0"), out),
              journal_client::AnswerCode::Ok)
        << out;
    const std::vector<journal_client::JournalEntry> entries = journal_client::ParseJournalJson(out);
    ASSERT_EQ(entries.size(), 2U);
    EXPECT_EQ(entries[0].message, "[INFO ] up");
    EXPECT_EQ(entries[0].priority, 6);
    EXPECT_EQ(entries[0].pid, 10);
    EXPECT_EQ(journal_client::ServiceOfCgroup(entries[0].cgroup), "alpha");
    EXPECT_EQ(entries[1].realtimeUs, 1764500000000001);
    EXPECT_EQ(entries[1].priority, 5);
    EXPECT_EQ(journal_client::ServiceOfCgroup(entries[1].cgroup), "pm");
    EXPECT_EQ(Lines(folder.Read("args.txt")),
              (std::vector<std::string>{"_SYSTEMD_CGROUP=/system.slice/tepegoz.service/task_alpha",
                                        "_SYSTEMD_CGROUP=/system.slice/tepegoz.service/task_pm", "-n",
                                        std::to_string(journal_server::max_services_lines), "--no-pager", "--all",
                                        "--quiet", "-o", "json", "--output-fields=MESSAGE,PRIORITY,_PID,_SYSTEMD_CGROUP",
                                        "--after-cursor=c0"}));
}

TEST(JournalClientTest, ReadsUnitStatus)
{
    const ScriptFolder folder{};
    const std::string systemctl = folder.Add("systemctl", "echo 'Active: active (running)'\n");
    journal_server::JournalServer server = Started("journalctl", systemctl);
    const journal_client::JournalClient client{server.BoundEndpoint()};
    std::string out{};
    EXPECT_EQ(client.ReadUnitStatus(out), journal_client::AnswerCode::Ok);
    EXPECT_EQ(out, "Active: active (running)\n");
}

TEST(JournalClientTest, ReadsMembers)
{
    const ScriptFolder folder{};
    journal_server::JournalServer server = Started("journalctl", "systemctl", FakeSystem(folder));
    const journal_client::JournalClient client{server.BoundEndpoint()};
    std::string out{};
    ASSERT_EQ(client.ReadMembers(out), journal_client::AnswerCode::Ok) << out;
    EXPECT_EQ(out, fake_members);
    ExpectSameCgroups(journal_client::ParseMembers(out),
                      {Cgroup("alpha", {Member(10, "python3", 2097152, "python3 /opt/main.py"), Member(20, "", 0, "")}),
                       Cgroup("beta", {})});
}

TEST(JournalClientTest, RefusedRequestCarriesServerText)
{
    journal_server::JournalServer server = Started("journalctl", "systemctl");
    const journal_client::JournalClient client{server.BoundEndpoint()};
    std::string out{};
    EXPECT_EQ(client.ReadJournal(Request(journal_server::TargetKind::Pid, "12a", 10, ""), out),
              journal_client::AnswerCode::Refused);
    EXPECT_EQ(out, journal_server::Describe(journal_server::RequestCode::BadPid));
    EXPECT_EQ(client.Ask({"tail"}, out), journal_client::AnswerCode::Refused);
    EXPECT_EQ(out, journal_server::Describe(journal_server::RequestCode::UnknownRequest));
}

TEST(JournalClientTest, NoAnswerEndsAfterTimeout)
{
    const StandInServer server{[](std::size_t, const std::vector<std::string>&) { return StandInAnswer{}; }};
    const journal_client::JournalClient client{server.endpoint, short_timeout};
    std::string out{};
    const auto asked = std::chrono::steady_clock::now();
    EXPECT_EQ(client.ReadVersion(out), journal_client::AnswerCode::NoAnswer);
    const auto waited = std::chrono::steady_clock::now() - asked;
    EXPECT_GE(waited, short_timeout);
    EXPECT_LT(waited, short_timeout + std::chrono::seconds{2});
    EXPECT_NE(out.find("no answer"), std::string::npos) << out;
    EXPECT_EQ(server.Received(), (std::vector<std::vector<std::string>>{{"version"}}));
}

TEST(JournalClientTest, RequestAfterNoAnswerIsAnswered)
{
    const StandInServer server{[](std::size_t index, const std::vector<std::string>&) {
        return index == 0 ? StandInAnswer{} : StandInAnswer{{"ok", "2"}};
    }};
    const journal_client::JournalClient client{server.endpoint, short_timeout};
    std::string out{};
    EXPECT_EQ(client.ReadVersion(out), journal_client::AnswerCode::NoAnswer);
    EXPECT_EQ(client.ReadVersion(out), journal_client::AnswerCode::Ok);
    EXPECT_EQ(out, "2");
    EXPECT_EQ(server.Received().size(), 2U);
}

TEST(JournalClientTest, LateAnswerIsNotTakenForTheNext)
{
    const StandInServer server{[](std::size_t index, const std::vector<std::string>& request) {
        return StandInAnswer{{"ok", request.front()}, index == 0 ? 2 * short_timeout : std::chrono::milliseconds{0}};
    }};
    const journal_client::JournalClient client{server.endpoint, short_timeout};
    std::string out{};
    EXPECT_EQ(client.Ask({"first"}, out), journal_client::AnswerCode::NoAnswer);
    for (int i = 0; i < 200 && server.Sent() == 0; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }

    ASSERT_EQ(server.Sent(), 1U);
    EXPECT_EQ(client.Ask({"second"}, out), journal_client::AnswerCode::Ok);
    EXPECT_EQ(out, "second");
}

TEST(JournalClientTest, MalformedRepliesAreBadReply)
{
    const std::vector<std::vector<std::string>> replies{{"ok"}, {"ok", "a", "b"}, {"maybe", "x"}, {"error", "why"}};
    const StandInServer server{[replies](std::size_t index, const std::vector<std::string>&) {
        return StandInAnswer{replies[index % replies.size()]};
    }};
    const journal_client::JournalClient client{server.endpoint, std::chrono::seconds{5}};
    std::string out{};
    EXPECT_EQ(client.ReadVersion(out), journal_client::AnswerCode::BadReply);
    EXPECT_EQ(client.ReadVersion(out), journal_client::AnswerCode::BadReply);
    EXPECT_EQ(client.ReadVersion(out), journal_client::AnswerCode::BadReply);
    EXPECT_EQ(client.ReadVersion(out), journal_client::AnswerCode::Refused);
    EXPECT_EQ(out, "why");
}

TEST(JournalClientTest, BadEndpointIsReported)
{
    std::string out{};
    EXPECT_EQ(journal_client::JournalClient{"not an endpoint"}.ReadVersion(out), journal_client::AnswerCode::BadEndpoint);
    EXPECT_FALSE(out.empty());
    EXPECT_EQ(journal_client::JournalClient{"tcp://127.0.0.1"}.ReadVersion(out), journal_client::AnswerCode::BadEndpoint);
}

TEST(JournalClientTest, MovedClientKeepsAsking)
{
    journal_server::JournalServer server = Started("journalctl", "systemctl");
    journal_client::JournalClient first{server.BoundEndpoint()};
    const journal_client::JournalClient second{std::move(first)};
    std::string out{};
    EXPECT_EQ(second.ReadVersion(out), journal_client::AnswerCode::Ok);
    EXPECT_EQ(first.ReadVersion(out), journal_client::AnswerCode::BadEndpoint);
}

TEST(JournalClientTest, ThreadsAskAtOnce)
{
    const ScriptFolder folder{};
    const std::string journalctl = folder.Add("journalctl", "echo '{\"MESSAGE\":\"m\"}'\n");
    journal_server::JournalServer server = Started(journalctl, "systemctl");
    const journal_client::JournalClient client{server.BoundEndpoint()};
    constexpr int threads = 8;
    constexpr int requests = 10;
    const std::string version = std::to_string(journal_server::protocol_version);
    std::atomic<int> answered{0};
    std::vector<std::thread> askers{};
    for (int t = 0; t < threads; ++t)
    {
        askers.emplace_back([&client, &answered, &version] {
            for (int i = 0; i < requests; ++i)
            {
                // The server runs one journalctl at a time, so most requests are the quick "version".
                std::string out{};
                const bool journal = i == 0;
                const journal_client::AnswerCode code =
                    journal ? client.ReadJournal(Request(journal_server::TargetKind::Manager, "", 5, ""), out)
                            : client.ReadVersion(out);
                if (code == journal_client::AnswerCode::Ok && out == (journal ? "{\"MESSAGE\":\"m\"}\n" : version))
                {
                    ++answered;
                }
            }
        });
    }

    for (std::thread& asker : askers)
    {
        asker.join();
    }

    EXPECT_EQ(answered, threads * requests);
}
