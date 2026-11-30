#include <gtest/gtest.h>

#include "LogRecorder.hpp"
#include "GatewayTestSupport.hpp"
#include "JournalServer.hpp"
#include "RuntimeHealth.hpp"
#include "WebGateway.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <httplib.h>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using Clock = std::chrono::steady_clock;
using gateway_test::FakeManager;
using gateway_test::Holds;
using gateway_test::ReadStream;
using gateway_test::Record;
using gateway_test::ServicesOnceReported;
using gateway_test::SettingsFor;
using gateway_test::WithUser;
using gateway_test::bad_request;
using gateway_test::decoded_user;
using gateway_test::loopback;
using gateway_test::no_manager;
using gateway_test::not_found;
using gateway_test::ok;
using gateway_test::service_unavailable;
using web_gateway::RecordCode;

constexpr int conflict = 409;
// Long enough for a recording's round, which comes every 2 s in a gateway, on a busy machine.
constexpr std::chrono::seconds record_wait{10};
constexpr std::chrono::milliseconds look_again_after{20};
constexpr std::chrono::milliseconds short_period{50};
constexpr std::chrono::milliseconds short_read_timeout{300};
constexpr std::chrono::seconds read_timeout{5};
// Times of journal lines: long before any recording, and long after the start of every one.
constexpr const char* old_time_us = "1000000";
constexpr const char* new_time_us = "4102444800000000";
constexpr std::size_t stamp_length = 15;
const journal_server::ManagerIdentity unit_identity =
    journal_server::IdentityFromCgroup("/system.slice/tepegoz.service", 4242);

// The journalctl that the journal server runs. It prints the lines of <name>.json in its own folder: all of them, or
// those after --after-cursor. <name> is the service of _SYSTEMD_CGROUP=..., or pm for the manager's unit.
const char* const stand_in_journalctl = R"script(#!/bin/sh
dir="$(dirname "$0")"
case "$1" in
    *task_*) name="${1##*task_}" ;;
    -u) name=pm ;;
    *) exit 0 ;;
esac
cursor=""
for arg in "$@"; do
    case "$arg" in
        --after-cursor=*) cursor="${arg#--after-cursor=}" ;;
    esac
done
[ -f "$dir/$name.json" ] || exit 0
if [ -z "$cursor" ]; then
    cat "$dir/$name.json"
else
    awk -v mark="\"__CURSOR\":\"$cursor\"" 'seen { print } index($0, mark) { seen = 1 }' "$dir/$name.json"
fi
)script";

// Why a request got no answer, such as WSL1's "Failed to read connection".
std::string Why(const httplib::Result& result)
{
    return httplib::to_string(result.error());
}

std::string FileText(const std::filesystem::path& path)
{
    std::ifstream file{path, std::ios::binary};
    return std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

std::size_t CountOf(std::string_view text, std::string_view part)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(part); at != std::string_view::npos; at = text.find(part, at + part.size()))
    {
        ++count;
    }
    return count;
}

bool WaitFor(const std::function<bool()>& done)
{
    const Clock::time_point deadline = Clock::now() + record_wait;
    while (!done())
    {
        if (Clock::now() > deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(look_again_after);
    }
    return true;
}

// The name the recorder gives a journal's file in a recording.
std::string FileOf(const std::string& id, const std::string& name)
{
    return name + "_" + id.substr(0, stamp_length) + ".log";
}

web_gateway::RecordChoice Choice(bool manager, std::vector<std::string> services)
{
    web_gateway::RecordChoice choice{};
    choice.manager = manager;
    choice.services = std::move(services);
    return choice;
}

// A folder of its own for a test, removed with it.
class ScratchFolder
{
public:
    ScratchFolder()
    {
        char pattern[] = "/tmp/record_area_test_XXXXXX";
        const char* made = ::mkdtemp(pattern);
        path = made != nullptr ? std::filesystem::path{made} : std::filesystem::path{};
    }

    ~ScratchFolder()
    {
        std::error_code ignored{};
        std::filesystem::remove_all(path, ignored);
    }

    ScratchFolder(const ScratchFolder&) = delete;
    ScratchFolder& operator=(const ScratchFolder&) = delete;

    std::filesystem::path path;
};

std::string WithJournalctl(const ScratchFolder& folder)
{
    const std::filesystem::path script = folder.path / "journalctl";
    std::ofstream{script} << stand_in_journalctl;
    std::filesystem::permissions(script, std::filesystem::perms::owner_all);
    return script.string();
}

// A real journal server on a free port, running the stand-in journalctl, and a records folder beside it.
class JournalFixture
{
public:
    JournalFixture()
        : server{"tcp://127.0.0.1:*", unit_identity, WithJournalctl(scratch), "systemctl"}
        , records{scratch.path / "records"}
    {
        std::string error{};
        EXPECT_EQ(server.Start(error), journal_server::StartCode::Ok) << error;
    }

    // Adds a line to the journal of a service, or of the manager as "pm".
    void Add(const std::string& name, const std::string& cursor, const std::string& timeUs,
             const std::string& message) const
    {
        std::ofstream{scratch.path / (name + ".json"), std::ios::app}
            << R"({"__CURSOR":")" << cursor << R"(","__REALTIME_TIMESTAMP":")" << timeUs
            << R"(","_HOSTNAME":"box","SYSLOG_IDENTIFIER":"app","_PID":"42","MESSAGE":")" << message << "\"}\n";
    }

    web_gateway::RecorderSettings Quick() const
    {
        return web_gateway::RecorderSettings{.folder = records.string(),
                                             .journal = server.BoundEndpoint(),
                                             .period = short_period,
                                             .maxBytes = web_gateway::max_recording_bytes,
                                             .readTimeout = read_timeout};
    }

    ScratchFolder scratch;
    journal_server::JournalServer server;
    std::filesystem::path records;
};

// A gateway with a stand-in manager that reports "steady" and "idle", the journal server and a records folder.
class GatewayFixture
{
public:
    GatewayFixture()
        : manager{{Record("steady", tepegoz::RuntimeState::Running, 100),
                   Record("idle", tepegoz::RuntimeState::Stopped, 0)}}
        , gateway{Settings()}
    {
    }

    bool Started()
    {
        return gateway.Start() == web_gateway::StartCode::Ok && static_cast<bool>(ServicesOnceReported(gateway.Port()));
    }

    httplib::Result Post(const std::string& path, const std::string& body,
                         const httplib::Headers& headers = WithUser())
    {
        httplib::Client client{loopback, gateway.Port()};
        return client.Post(path, headers, body, "application/json");
    }

    httplib::Result Get(const std::string& path)
    {
        httplib::Client client{loopback, gateway.Port()};
        return client.Get(path);
    }

    // Starts a recording of steady and gives its id, or an empty one.
    std::string Recording()
    {
        const httplib::Result started = Post("/api/records/start", R"({"services": ["steady"]})");
        if (!started || started->status != ok)
        {
            ADD_FAILURE() << (started ? started->body : httplib::to_string(started.error()));
            return std::string{};
        }

        const std::string marker = "\"id\":\"";
        const std::size_t at = started->body.find(marker);
        const std::size_t end = started->body.find('"', at + marker.size());
        return at == std::string::npos ? std::string{} : started->body.substr(at + marker.size(), end - at - marker.size());
    }

    JournalFixture journal;
    FakeManager manager;
    web_gateway::WebGateway gateway;

private:
    web_gateway::Settings Settings() const
    {
        web_gateway::Settings settings = SettingsFor(manager.endpoint);
        settings.journal = journal.server.BoundEndpoint();
        settings.recordsFolder = journal.records.string();
        return settings;
    }
};

} // namespace

TEST(RecordAreaTest, RecorderKeepsTheLinesWrittenFromTheStartOn)
{
    const JournalFixture fixture{};
    fixture.Add("steady", "s1", old_time_us, "before the start");
    web_gateway::ChangeSignal signal{};
    web_gateway::LogRecorder recorder{fixture.Quick(), signal};
    recorder.Start();

    std::string id{};
    ASSERT_EQ(recorder.StartRecording(Choice(false, {"steady"}), decoded_user, id), RecordCode::Ok) << id;
    fixture.Add("steady", "s2", new_time_us, "after the start");
    const std::filesystem::path file = fixture.records / id / FileOf(id, "steady");
    EXPECT_TRUE(WaitFor([&file] { return Holds(FileText(file), "after the start"); }));

    std::string stopped{};
    EXPECT_EQ(recorder.StopRecording(decoded_user, stopped), RecordCode::Ok);
    EXPECT_EQ(stopped, id);
    const std::string text = FileText(file);
    EXPECT_FALSE(Holds(text, "before the start")) << text;
    EXPECT_TRUE(Holds(text, " box app[42]: after the start\n")) << text;
}

TEST(RecordAreaTest, RecorderFollowsEachJournalByItsCursor)
{
    const JournalFixture fixture{};
    web_gateway::ChangeSignal signal{};
    web_gateway::LogRecorder recorder{fixture.Quick(), signal};
    recorder.Start();

    std::string id{};
    ASSERT_EQ(recorder.StartRecording(Choice(true, {"steady"}), decoded_user, id), RecordCode::Ok) << id;
    const std::filesystem::path service = fixture.records / id / FileOf(id, "steady");
    const std::filesystem::path manager = fixture.records / id / FileOf(id, "pm");
    const std::vector<std::string> words{"one", "two", "three"};
    for (std::size_t i = 0; i < words.size(); ++i)
    {
        fixture.Add("steady", "s" + std::to_string(i), new_time_us, words[i]);
        fixture.Add("pm", "m" + std::to_string(i), new_time_us, "manager " + words[i]);
        EXPECT_TRUE(WaitFor([&service, &manager, &words, i]
            {
                return Holds(FileText(service), ": " + words[i] + "\n") &&
                       Holds(FileText(manager), ": manager " + words[i] + "\n");
            }))
            << words[i];
    }

    std::string stopped{};
    EXPECT_EQ(recorder.StopRecording(decoded_user, stopped), RecordCode::Ok);
    const std::string text = FileText(service);
    EXPECT_EQ(CountOf(text, "\n"), 3U) << text;
    EXPECT_EQ(CountOf(text, ": one\n"), 1U) << text;
    EXPECT_LT(text.find(": one\n"), text.find(": two\n")) << text;
    EXPECT_LT(text.find(": two\n"), text.find(": three\n")) << text;
    EXPECT_EQ(CountOf(FileText(manager), "\n"), 3U);
}

TEST(RecordAreaTest, RecordingStopsByItselfAtTheLimit)
{
    const JournalFixture fixture{};
    web_gateway::RecorderSettings settings = fixture.Quick();
    settings.maxBytes = 100;
    web_gateway::ChangeSignal signal{};
    web_gateway::LogRecorder recorder{settings, signal};
    recorder.Start();

    std::string id{};
    ASSERT_EQ(recorder.StartRecording(Choice(false, {"steady"}), decoded_user, id), RecordCode::Ok) << id;
    for (int i = 0; i < 5; ++i)
    {
        fixture.Add("steady", "s" + std::to_string(i), new_time_us, "a line long enough to fill the limit soon");
    }

    EXPECT_TRUE(WaitFor([&recorder] { return Holds(recorder.Json(), "\"running\":null"); })) << recorder.Json();
    EXPECT_TRUE(Holds(recorder.Json(), "\"ended\":\"stopped at the limit of 100 bytes\"")) << recorder.Json();
    std::string out{};
    EXPECT_EQ(recorder.StopRecording(decoded_user, out), RecordCode::NotRecording);
    // A round writes whole reads: the file can pass the limit, by the lines of one read.
    EXPECT_GE(FileText(fixture.records / id / FileOf(id, "steady")).size(), 100U);
}

TEST(RecordAreaTest, JournalServerThatDoesNotAnswerIsShownAndDoesNotHoldUpTheStop)
{
    const ScratchFolder folder{};
    web_gateway::RecorderSettings settings{.folder = (folder.path / "records").string(),
                                           .journal = no_manager,
                                           .period = short_period,
                                           .maxBytes = web_gateway::max_recording_bytes,
                                           .readTimeout = short_read_timeout};
    web_gateway::ChangeSignal signal{};
    web_gateway::LogRecorder recorder{settings, signal};
    recorder.Start();

    std::string id{};
    ASSERT_EQ(recorder.StartRecording(Choice(true, {"steady"}), decoded_user, id), RecordCode::Ok) << id;
    EXPECT_TRUE(WaitFor([&recorder] { return Holds(recorder.Json(), "no answer from the journal server"); }))
        << recorder.Json();

    const Clock::time_point before = Clock::now();
    std::string stopped{};
    EXPECT_EQ(recorder.StopRecording(decoded_user, stopped), RecordCode::Ok);
    EXPECT_LT(Clock::now() - before, 2 * short_read_timeout + std::chrono::seconds{1});
    // The files were made at the start, and stay.
    EXPECT_TRUE(std::filesystem::exists(folder.path / "records" / id / FileOf(id, "pm")));
}

TEST(RecordAreaTest, OneRecordingRunsAtATime)
{
    const JournalFixture fixture{};
    web_gateway::ChangeSignal signal{};
    web_gateway::LogRecorder recorder{fixture.Quick(), signal};
    recorder.Start();

    std::string out{};
    EXPECT_EQ(recorder.StopRecording(decoded_user, out), RecordCode::NotRecording);
    std::string first{};
    ASSERT_EQ(recorder.StartRecording(Choice(false, {"steady"}), decoded_user, first), RecordCode::Ok) << first;
    EXPECT_EQ(recorder.StartRecording(Choice(true, {}), decoded_user, out), RecordCode::AlreadyRecording);
    EXPECT_TRUE(Holds(out, first)) << out;
    ASSERT_EQ(recorder.StopRecording(decoded_user, out), RecordCode::Ok);

    // Begun within the same second, the next gets a folder of its own.
    std::string second{};
    ASSERT_EQ(recorder.StartRecording(Choice(true, {}), decoded_user, second), RecordCode::Ok) << second;
    EXPECT_NE(second, first);
    if (second.substr(0, stamp_length) == first.substr(0, stamp_length))
    {
        EXPECT_EQ(second, first + "_2");
    }

    const std::vector<web_gateway::RecordFolder> folders = recorder.List();
    ASSERT_EQ(folders.size(), 2U);
    EXPECT_EQ(folders[0].id, second);
    EXPECT_EQ(folders[1].id, first);
}

TEST(RecordAreaTest, ChoiceThatMakesNoFileIsRefused)
{
    const JournalFixture fixture{};
    web_gateway::ChangeSignal signal{};
    web_gateway::LogRecorder recorder{fixture.Quick(), signal};
    recorder.Start();

    std::string out{};
    EXPECT_EQ(recorder.StartRecording(Choice(false, {}), decoded_user, out), RecordCode::NothingChosen);
    for (const std::string& name : {std::string{"a/b"}, std::string{".."}, std::string{"x..y"}, std::string{"pm"},
                                    std::string{"tab\there"}, std::string{""}, std::string(64, 'a')})
    {
        EXPECT_EQ(recorder.StartRecording(Choice(true, {"steady", name}), decoded_user, out), RecordCode::BadName)
            << name;
    }
    EXPECT_TRUE(recorder.List().empty());
}

TEST(RecordAreaTest, FolderThatCannotBeMadeFails)
{
    const JournalFixture fixture{};
    std::ofstream{fixture.scratch.path / "plain"} << "a file, not a folder";
    web_gateway::RecorderSettings settings = fixture.Quick();
    settings.folder = (fixture.scratch.path / "plain" / "records").string();
    web_gateway::ChangeSignal signal{};
    web_gateway::LogRecorder recorder{settings, signal};
    recorder.Start();

    std::string out{};
    EXPECT_EQ(recorder.StartRecording(Choice(true, {}), decoded_user, out), RecordCode::FolderFailed);
    EXPECT_TRUE(Holds(out, "cannot make")) << out;
    EXPECT_TRUE(Holds(recorder.Json(), "\"running\":null")) << recorder.Json();
}

TEST(RecordAreaTest, ListHoldsOnlyRecordingsAndTheirLogFiles)
{
    const ScratchFolder folder{};
    const std::filesystem::path records = folder.path / "records";
    const std::filesystem::path recording = records / "20261130_101502";
    std::filesystem::create_directories(recording / "inner.log");
    std::filesystem::create_directories(records / "not_a_recording");
    std::ofstream{recording / "steady_20261130_101502.log"} << "kept\n";
    std::ofstream{recording / "notes.txt"} << "not a log\n";
    std::ofstream{records / "not_a_recording" / "other.log"} << "not in a recording\n";
    std::error_code linked{};
    std::filesystem::create_symlink("/etc/passwd", recording / "passwd.log", linked);
    std::filesystem::create_directory_symlink(recording, records / "20261130_101503", linked);
    web_gateway::RecorderSettings settings{};
    settings.folder = records.string();
    web_gateway::ChangeSignal signal{};
    const web_gateway::LogRecorder recorder{settings, signal};

    const std::vector<web_gateway::RecordFolder> folders = recorder.List();
    ASSERT_EQ(folders.size(), 1U);
    EXPECT_EQ(folders[0].id, "20261130_101502");
    ASSERT_EQ(folders[0].files.size(), 1U);
    EXPECT_EQ(folders[0].files[0].name, "steady_20261130_101502.log");
    EXPECT_EQ(folders[0].files[0].bytes, 5U);

    const std::optional<std::string> path = recorder.FilePath("20261130_101502", "steady_20261130_101502.log");
    ASSERT_TRUE(path.has_value());
    EXPECT_EQ(path.value(), (recording / "steady_20261130_101502.log").string());
    const std::vector<std::pair<std::string, std::string>> refused{
        {"20261130_101502", "notes.txt"},
        {"20261130_101502", "passwd.log"},
        {"20261130_101502", "inner.log"},
        {"20261130_101502", "../20261130_101502/steady_20261130_101502.log"},
        {"20261130_101502", "/etc/passwd"},
        {"20261130_101502", ".."},
        {"20261130_101502", ""},
        {"20261130_101503", "steady_20261130_101502.log"},
        {"not_a_recording", "other.log"},
        {"../records/20261130_101502", "steady_20261130_101502.log"},
        {records.string() + "/20261130_101502", "steady_20261130_101502.log"},
        {"", "steady_20261130_101502.log"},
    };
    for (const std::pair<std::string, std::string>& request : refused)
    {
        EXPECT_FALSE(recorder.FilePath(request.first, request.second).has_value())
            << request.first << " " << request.second;
    }
}

TEST(RecordAreaTest, RecordingIsOffWithoutAFolder)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};

    const httplib::Result state = client.Get("/api/records");
    ASSERT_TRUE(state) << Why(state);
    EXPECT_EQ(state->status, ok);
    EXPECT_EQ(state->get_header_value("Content-Type"), "application/json");
    EXPECT_TRUE(Holds(state->body, "\"enabled\":false")) << state->body;
    EXPECT_TRUE(Holds(state->body, "\"running\":null,\"recordings\":[]")) << state->body;

    const httplib::Result started = client.Post("/api/records/start", WithUser(), R"({"manager": true})",
                                                "application/json");
    ASSERT_TRUE(started) << Why(started);
    EXPECT_EQ(started->status, service_unavailable);
    EXPECT_TRUE(Holds(started->body, "--records")) << started->body;
}

TEST(RecordAreaTest, StartAndStopAreRecordedWithTheName)
{
    GatewayFixture fixture{};
    ASSERT_TRUE(fixture.Started());

    const httplib::Result started = fixture.Post("/api/records/start", R"({"manager": true, "services": ["steady"]})");
    ASSERT_TRUE(started) << Why(started);
    ASSERT_EQ(started->status, ok) << started->body;
    const httplib::Result running = fixture.Get("/api/records");
    ASSERT_TRUE(running) << Why(running);
    EXPECT_TRUE(Holds(running->body, "\"enabled\":true")) << running->body;
    EXPECT_TRUE(Holds(running->body, std::string{"\"startedBy\":\""} + decoded_user + "\",\"journals\":[")) << running->body;
    EXPECT_TRUE(Holds(running->body, "{\"manager\":true,\"name\":\"pm\",\"file\":\"pm_")) << running->body;
    EXPECT_TRUE(Holds(running->body, "{\"manager\":false,\"name\":\"steady\",\"file\":\"steady_")) << running->body;
    EXPECT_TRUE(Holds(running->body, "\"running\":true")) << running->body;

    const httplib::Result stopped = fixture.Post("/api/records/stop", "");
    ASSERT_TRUE(stopped) << Why(stopped);
    EXPECT_EQ(stopped->status, ok) << stopped->body;
    const httplib::Result after = fixture.Get("/api/records");
    ASSERT_TRUE(after) << Why(after);
    EXPECT_TRUE(Holds(after->body, "\"running\":null")) << after->body;
    EXPECT_TRUE(Holds(after->body, std::string{"\"ended\":\"stopped by "} + decoded_user + "\"")) << after->body;
    EXPECT_TRUE(Holds(after->body, "\"files\":[{\"name\":\"pm_")) << after->body;

    const httplib::Result actions = fixture.Get("/api/actions");
    ASSERT_TRUE(actions) << Why(actions);
    EXPECT_TRUE(Holds(actions->body, "\"what\":\"record the manager, steady\",\"outcome\":\"recording into "))
        << actions->body;
    EXPECT_TRUE(Holds(actions->body, "\"what\":\"stop recording\",\"outcome\":\"stopped ")) << actions->body;
    EXPECT_TRUE(Holds(actions->body, std::string{"\"user\":\""} + decoded_user + "\"")) << actions->body;
}

TEST(RecordAreaTest, StartWhileOneRunsAndStopWithoutOneAreRefused)
{
    GatewayFixture fixture{};
    ASSERT_TRUE(fixture.Started());

    const httplib::Result idle = fixture.Post("/api/records/stop", "");
    ASSERT_TRUE(idle) << Why(idle);
    EXPECT_EQ(idle->status, conflict) << idle->body;
    ASSERT_FALSE(fixture.Recording().empty());
    const httplib::Result again = fixture.Post("/api/records/start", R"({"manager": true})");
    ASSERT_TRUE(again) << Why(again);
    EXPECT_EQ(again->status, conflict) << again->body;
}

TEST(RecordAreaTest, StartWithoutANameIsRefused)
{
    GatewayFixture fixture{};
    ASSERT_TRUE(fixture.Started());
    const httplib::Result result = fixture.Post("/api/records/start", R"({"manager": true})", httplib::Headers{});
    ASSERT_TRUE(result) << Why(result);
    EXPECT_EQ(result->status, bad_request);
    EXPECT_FALSE(std::filesystem::exists(fixture.journal.records));
}

TEST(RecordAreaTest, StartOfAServiceNotReportedIsNotFound)
{
    GatewayFixture fixture{};
    ASSERT_TRUE(fixture.Started());
    for (const std::string& name : {"nosuch", "all"})
    {
        const httplib::Result result = fixture.Post("/api/records/start", "{\"services\": [\"" + name + "\"]}");
        ASSERT_TRUE(result) << name << " " << Why(result);
        EXPECT_EQ(result->status, not_found) << name << " " << result->body;
    }
    EXPECT_FALSE(std::filesystem::exists(fixture.journal.records));
}

TEST(RecordAreaTest, StartWithABodyThatCannotBeReadIsRefused)
{
    GatewayFixture fixture{};
    ASSERT_TRUE(fixture.Started());
    for (const std::string& body : {"", "not json", "[1, 2]", R"({"services": "steady"})", R"({"services": [1]})",
                                    R"({"manager": "yes"})", "{}", R"({"manager": false, "services": []})"})
    {
        const httplib::Result result = fixture.Post("/api/records/start", body);
        ASSERT_TRUE(result) << body << " " << Why(result);
        EXPECT_EQ(result->status, bad_request) << body << " " << result->body;
    }
    EXPECT_FALSE(std::filesystem::exists(fixture.journal.records));
}

TEST(RecordAreaTest, DownloadSendsTheRecordedFileAsAnAttachment)
{
    GatewayFixture fixture{};
    ASSERT_TRUE(fixture.Started());
    const std::string id = fixture.Recording();
    ASSERT_FALSE(id.empty());
    fixture.journal.Add("steady", "s1", new_time_us, "to download");
    const std::string file = FileOf(id, "steady");
    const std::filesystem::path path = fixture.journal.records / id / file;
    ASSERT_TRUE(WaitFor([&path] { return Holds(FileText(path), "to download"); }));

    const httplib::Result result = fixture.Get("/api/records/" + id + "/" + file);
    ASSERT_TRUE(result) << Why(result);
    EXPECT_EQ(result->status, ok);
    EXPECT_EQ(result->get_header_value("Content-Type"), "text/plain; charset=utf-8");
    EXPECT_EQ(result->get_header_value("Content-Disposition"),
              "attachment; filename=\"" + file + "\"; filename*=UTF-8''" + file);
    EXPECT_EQ(result->body, FileText(path));
    EXPECT_TRUE(Holds(result->body, ": to download\n")) << result->body;
}

TEST(RecordAreaTest, DownloadOfAnythingNotListedIsNotFound)
{
    GatewayFixture fixture{};
    ASSERT_TRUE(fixture.Started());
    const std::string id = fixture.Recording();
    ASSERT_FALSE(id.empty());
    const std::string file = FileOf(id, "steady");
    std::ofstream{fixture.journal.records / id / "secret.txt"} << "not a log\n";

    for (const std::string& path : {"/api/records/" + id + "/secret.txt", "/api/records/" + id + "/other.log",
                                    "/api/records/" + id + "/..%2F..%2Fjournalctl",
                                    "/api/records/" + id + "/%2Fetc%2Fpasswd", "/api/records/..%2F" + id + "/" + file,
                                    "/api/records/20000101_000000/" + file, "/api/records/" + id + "/..",
                                    "/api/records/" + id})
    {
        const httplib::Result result = fixture.Get(path);
        ASSERT_TRUE(result) << path << " " << Why(result);
        EXPECT_EQ(result->status, not_found) << path;
        EXPECT_FALSE(Holds(result->body, "#!/bin/sh")) << path;
    }
}

TEST(RecordAreaTest, StreamSendsTheRecordings)
{
    GatewayFixture fixture{};
    ASSERT_TRUE(fixture.Started());
    const std::string id = fixture.Recording();
    ASSERT_FALSE(id.empty());
    const std::string text = ReadStream(fixture.gateway.Port(), "\"recordings\":[");
    EXPECT_TRUE(Holds(text, "event: records\ndata: {\"enabled\":true,")) << text;
    EXPECT_TRUE(Holds(text, "\"running\":{\"id\":\"" + id + "\"")) << text;
}
