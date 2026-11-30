#include <gtest/gtest.h>

#include "WebGateway.hpp"
#include "ConfigSection.hpp"
#include "RuntimeHealth.hpp"
#include "StatusTable.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <httplib.h>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <zmq.hpp>

namespace
{

using Clock = std::chrono::steady_clock;

constexpr std::chrono::milliseconds report_period{50};
constexpr std::chrono::milliseconds ask_again_after{20};
constexpr std::chrono::seconds answer_timeout{5};
// Long enough for a stream to notice that its reader has gone: it writes at least once each quiet_period.
constexpr std::chrono::seconds stream_close_timeout{10};
constexpr std::int64_t nanoseconds_per_second = 1000000000;
constexpr std::uint64_t megabyte = 1024 * 1024;
constexpr int ok = 200;
constexpr int forbidden = 403;
constexpr int service_unavailable = 503;
constexpr const char* loopback = "127.0.0.1";
// Nothing listens on port 1, so a gateway sent there gets no report.
constexpr const char* no_manager = "tcp://127.0.0.1:1";

// A service that has run for 90 s.
status_table::ServiceSample Sample(const std::string& name, status_table::ServiceState state, int pid)
{
    status_table::ServiceSample sample{};
    sample.name = name;
    sample.state = state;
    sample.pid = pid;
    sample.memoryBytes = 64 * megabyte;
    sample.startNs = 1000 * nanoseconds_per_second;
    sample.lastSeenNs = sample.startNs;
    sample.snapshotNs = sample.startNs + 90 * nanoseconds_per_second;
    return sample;
}

tepegoz::DetailedHealthReport Record(const std::string& name, tepegoz::RuntimeState state, int pid)
{
    tepegoz::DetailedHealthReport record{};
    std::strncpy(record.processName, name.c_str(), sizeof(record.processName) - 1);
    record.pid = pid;
    record.runtimeHealth.state = state;
    record.memoryUsageInBytes = 64 * megabyte;
    record.snapshotTime = std::chrono::system_clock::now();
    record.runtimeHealth.startTime = record.snapshotTime - std::chrono::seconds{90};
    record.runtimeHealth.lastSeen = record.runtimeHealth.startTime;
    return record;
}

// A stand-in manager: publishes its services' reports as the real one does.
class FakeManager
{
public:
    explicit FakeManager(std::vector<tepegoz::DetailedHealthReport> services)
        : services{std::move(services)}
        , publisher{context, zmq::socket_type::pub}
    {
        publisher.set(zmq::sockopt::linger, 0);
        publisher.bind("tcp://127.0.0.1:*");
        endpoint = publisher.get(zmq::sockopt::last_endpoint);
        thread = std::thread{[this] { Run(); }};
    }

    FakeManager(const FakeManager&) = delete;
    FakeManager& operator=(const FakeManager&) = delete;

    ~FakeManager()
    {
        running = false;
        thread.join();
    }

    std::string endpoint;

private:
    void Run()
    {
        while (running)
        {
            std::string bytes(services.size() * sizeof(tepegoz::DetailedHealthReport), '\0');
            std::memcpy(bytes.data(), services.data(), bytes.size());
            (void)publisher.send(zmq::buffer(bytes), zmq::send_flags::none);
            std::this_thread::sleep_for(report_period);
        }
    }

    std::vector<tepegoz::DetailedHealthReport> services;
    zmq::context_t context;
    zmq::socket_t publisher;
    std::atomic<bool> running{true};
    std::thread thread;
};

// A listening socket on the loopback address with SO_REUSEADDR, as the gateway's is; port 0 takes a free one.
// Returns the socket, or -1 when the port cannot be had.
int ReusableListener(int port)
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    const int on = 1;
    ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    ::inet_pton(AF_INET, loopback, &address.sin_addr);
    if (::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener, 1) != 0)
    {
        ::close(listener);
        return -1;
    }

    return listener;
}

// Linux refuses a second listener on a port in use, also with SO_REUSEADDR. WSL1 follows Windows and lets it in.
bool SecondListenerIsRefused()
{
    const int first = ReusableListener(0);
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    ::getsockname(first, reinterpret_cast<sockaddr*>(&address), &length);
    const int second = ReusableListener(ntohs(address.sin_port));
    const bool refused = second < 0;
    if (!refused)
    {
        ::close(second);
    }
    ::close(first);
    return refused;
}

web_gateway::Settings SettingsFor(const std::string& reports)
{
    web_gateway::Settings settings{};
    settings.reports = reports;
    settings.port = web_gateway::any_free_port;
    return settings;
}

bool Holds(std::string_view text, std::string_view part)
{
    return text.find(part) != std::string_view::npos;
}

// Asks for the services until the gateway has a report, or the time is up; the last answer. Giving up is a
// failure that tells what the gateway answered meanwhile.
httplib::Result ServicesOnceReported(int port)
{
    httplib::Client client{loopback, port};
    const Clock::time_point deadline = Clock::now() + answer_timeout;
    int unanswered = 0;
    int withoutReport = 0;
    while (true)
    {
        httplib::Result result = client.Get("/api/services");
        if (result && result->status == ok)
        {
            return result;
        }

        unanswered += result ? 0 : 1;
        withoutReport += result ? 1 : 0;
        if (Clock::now() > deadline)
        {
            ADD_FAILURE() << "No report within " << answer_timeout.count() << " s: " << withoutReport
                          << " answers without one, " << unanswered << " requests without an answer, the last: "
                          << httplib::to_string(result.error());
            return result;
        }

        std::this_thread::sleep_for(ask_again_after);
    }
}

// Reads the stream of events until it holds until, or the time is up; what was read.
std::string ReadStream(int port, std::string_view until)
{
    httplib::Client client{loopback, port};
    const Clock::time_point deadline = Clock::now() + answer_timeout;
    std::string text{};
    (void)client.Get("/api/events", [&text, until, deadline](const char* data, std::size_t length)
        {
            text.append(data, length);
            return !Holds(text, until) && Clock::now() < deadline;
        });
    return text;
}

// Opens a stream and closes it at once; the status it was answered with, or 0 without an answer.
int StreamStatus(int port)
{
    httplib::Client client{loopback, port};
    int status = 0;
    (void)client.Get(
        "/api/events",
        [&status](const httplib::Response& response)
        {
            status = response.status;
            return false;
        },
        [](const char*, std::size_t) { return false; });
    return status;
}

} // namespace

TEST(WebGatewayTest, ServicesJsonHoldsTheValuesOfTheStatusTable)
{
    status_table::StatusTable table{};
    table.Update({Sample("steady", status_table::ServiceState::Running, 100)});
    const std::string json = web_gateway::ServicesJson(table, "host");
    EXPECT_TRUE(Holds(json, "\"machine\":\"host\"")) << json;
    EXPECT_TRUE(Holds(json, "\"name\":\"steady\"")) << json;
    EXPECT_TRUE(Holds(json, "\"state\":\"Running\"")) << json;
    EXPECT_TRUE(Holds(json, "\"alive\":true")) << json;
    EXPECT_TRUE(Holds(json, "\"pid\":100")) << json;
    EXPECT_TRUE(Holds(json, "\"uptime\":\"01:30\"")) << json;
    EXPECT_TRUE(Holds(json, "\"memory\":\"64.0 MB\"")) << json;
    EXPECT_TRUE(Holds(json, "\"restarts\":0")) << json;
}

TEST(WebGatewayTest, ServicesJsonHasNoCpuFigureBeforeASecondReport)
{
    status_table::StatusTable table{};
    table.Update({Sample("steady", status_table::ServiceState::Running, 100)});
    EXPECT_TRUE(Holds(web_gateway::ServicesJson(table, "host"), "\"cpuPercent\":null"));
}

TEST(WebGatewayTest, ServicesJsonHoldsTheCpuFigureOfTwoReports)
{
    status_table::StatusTable table{};
    status_table::ServiceSample sample = Sample("steady", status_table::ServiceState::Running, 100);
    table.Update({sample});
    // Half a second of CPU time in one second.
    sample.cpuUsec += 500000;
    sample.snapshotNs += nanoseconds_per_second;
    table.Update({sample});
    const std::string json = web_gateway::ServicesJson(table, "host");
    EXPECT_TRUE(Holds(json, "\"cpuPercent\":50.0")) << json;
}

TEST(WebGatewayTest, ServicesJsonOfStoppedServiceHasNoValues)
{
    status_table::StatusTable table{};
    table.Update({Sample("idle", status_table::ServiceState::Stopped, 0)});
    const std::string json = web_gateway::ServicesJson(table, "host");
    EXPECT_TRUE(Holds(json, "\"alive\":false")) << json;
    EXPECT_TRUE(Holds(json, "\"pid\":null")) << json;
    EXPECT_TRUE(Holds(json, "\"uptime\":null")) << json;
    EXPECT_TRUE(Holds(json, "\"memory\":null")) << json;
    EXPECT_TRUE(Holds(json, "\"heartbeat\":null")) << json;
}

TEST(WebGatewayTest, ServicesJsonTellsMissedHeartbeats)
{
    status_table::StatusTable table{};
    status_table::ServiceSample sample = Sample("silent", status_table::ServiceState::Unhealthy, 100);
    sample.missedBeats = 7;
    table.Update({sample});
    const std::string json = web_gateway::ServicesJson(table, "host");
    EXPECT_TRUE(Holds(json, "\"heartbeat\":\"7 missed\"")) << json;
    EXPECT_TRUE(Holds(json, "\"missedBeats\":7")) << json;
}

TEST(WebGatewayTest, ServicesJsonTellsTheAgeOfTheLastHeartbeat)
{
    status_table::StatusTable table{};
    status_table::ServiceSample sample = Sample("beating", status_table::ServiceState::Running, 100);
    sample.lastSeenNs = sample.snapshotNs - nanoseconds_per_second / 2;
    table.Update({sample});
    const std::string json = web_gateway::ServicesJson(table, "host");
    EXPECT_TRUE(Holds(json, "\"heartbeat\":\"0.5s ago\"")) << json;
}

TEST(WebGatewayTest, ServicesJsonReadsBackWithANameThatNeedsEscaping)
{
    status_table::StatusTable table{};
    table.Update({Sample("quo\"te\\d", status_table::ServiceState::Running, 100)});

    config_section::ConfigValue document{};
    std::string error{};
    ASSERT_EQ(config_section::ParseConfigText(web_gateway::ServicesJson(table, "host"), document, error),
              config_section::LoadCode::Ok)
        << error;
    const config_section::ConfigValue* services = config_section::FindValue(document, "services");
    ASSERT_NE(services, nullptr);
    ASSERT_EQ(services->children.size(), 1U);
    const config_section::ConfigValue* name = config_section::FindValue(services->children[0], "name");
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(name->text, "quo\"te\\d");
}

TEST(WebGatewayTest, ServicesJsonWithoutServicesHasAnEmptyList)
{
    const status_table::StatusTable table{};
    EXPECT_EQ(web_gateway::ServicesJson(table, "host"), "{\"machine\":\"host\",\"services\":[]}");
}

TEST(WebGatewayTest, IsOwnHostAcceptsThisMachinesNamesWithThePort)
{
    EXPECT_TRUE(web_gateway::IsOwnHost("localhost:6672", "127.0.0.1", 6672));
    EXPECT_TRUE(web_gateway::IsOwnHost("LocalHost:6672", "127.0.0.1", 6672));
    EXPECT_TRUE(web_gateway::IsOwnHost("127.0.0.1:6672", "127.0.0.1", 6672));
    EXPECT_TRUE(web_gateway::IsOwnHost("[::1]:6672", "::1", 6672));
}

TEST(WebGatewayTest, IsOwnHostAcceptsTheListenAddress)
{
    EXPECT_TRUE(web_gateway::IsOwnHost("192.168.1.20:6672", "192.168.1.20", 6672));
    EXPECT_TRUE(web_gateway::IsOwnHost("[fe80::1]:6672", "fe80::1", 6672));
}

TEST(WebGatewayTest, IsOwnHostRefusesAnotherName)
{
    EXPECT_FALSE(web_gateway::IsOwnHost("evil.example:6672", "127.0.0.1", 6672));
    EXPECT_FALSE(web_gateway::IsOwnHost("192.168.1.20:6672", "127.0.0.1", 6672));
    EXPECT_FALSE(web_gateway::IsOwnHost("localhost.evil.example:6672", "127.0.0.1", 6672));
    EXPECT_FALSE(web_gateway::IsOwnHost("", "127.0.0.1", 6672));
    EXPECT_FALSE(web_gateway::IsOwnHost(":6672", "127.0.0.1", 6672));
}

TEST(WebGatewayTest, IsOwnHostRefusesAnotherPort)
{
    EXPECT_FALSE(web_gateway::IsOwnHost("localhost:6673", "127.0.0.1", 6672));
    EXPECT_FALSE(web_gateway::IsOwnHost("localhost", "127.0.0.1", 6672));
}

TEST(WebGatewayTest, IsOwnHostWithoutAPortIsPort80)
{
    EXPECT_TRUE(web_gateway::IsOwnHost("localhost", "127.0.0.1", 80));
    EXPECT_TRUE(web_gateway::IsOwnHost("localhost:80", "127.0.0.1", 80));
}

TEST(WebGatewayTest, PortIsZeroBeforeStart)
{
    const web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    EXPECT_EQ(gateway.Port(), 0);
}

TEST(WebGatewayTest, StartTwiceReturnsAlreadyStarted)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    EXPECT_GT(gateway.Port(), 0);
    EXPECT_EQ(gateway.Start(), web_gateway::StartCode::AlreadyStarted);
}

TEST(WebGatewayTest, SecondGatewayOnTheSamePortFailsToBind)
{
    if (!SecondListenerIsRefused())
    {
        GTEST_SKIP() << "This system lets a second listener take a port in use (WSL1 does); Linux refuses it.";
    }

    web_gateway::WebGateway first{SettingsFor(no_manager)};
    ASSERT_EQ(first.Start(), web_gateway::StartCode::Ok);

    web_gateway::Settings same = SettingsFor(no_manager);
    same.port = first.Port();
    web_gateway::WebGateway second{same};
    EXPECT_EQ(second.Start(), web_gateway::StartCode::BindFailed);
}

TEST(WebGatewayTest, ServesThePageAndItsFiles)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};

    const httplib::Result page = client.Get("/");
    ASSERT_TRUE(page);
    EXPECT_EQ(page->status, ok);
    EXPECT_EQ(page->get_header_value("Content-Type"), "text/html; charset=utf-8");
    EXPECT_TRUE(Holds(page->body, "<script src=\"goz.js\"></script>"));

    const httplib::Result script = client.Get("/goz.js");
    ASSERT_TRUE(script);
    EXPECT_EQ(script->status, ok);
    EXPECT_EQ(script->get_header_value("Content-Type"), "text/javascript; charset=utf-8");
    EXPECT_TRUE(Holds(script->body, "new EventSource('api/events')"));

    const httplib::Result style = client.Get("/goz.css");
    ASSERT_TRUE(style);
    EXPECT_EQ(style->status, ok);
    EXPECT_EQ(style->get_header_value("Content-Type"), "text/css; charset=utf-8");
}

TEST(WebGatewayTest, UnknownPathIsNotFound)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result result = client.Get("/etc/passwd");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, 404);
}

TEST(WebGatewayTest, EveryAnswerForbidsFramingAndOtherSources)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result page = client.Get("/");
    ASSERT_TRUE(page);
    EXPECT_EQ(page->get_header_value("Content-Security-Policy"), "default-src 'self'; frame-ancestors 'none'");
    EXPECT_EQ(page->get_header_value("X-Content-Type-Options"), "nosniff");
    EXPECT_EQ(page->get_header_value("X-Frame-Options"), "DENY");
    EXPECT_EQ(page->get_header_value("Cache-Control"), "no-store");
}

TEST(WebGatewayTest, RequestUnderAnotherHostNameIsRefused)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};
    const httplib::Headers headers{{"Host", "evil.example:" + std::to_string(gateway.Port())}};

    const httplib::Result page = client.Get("/", headers);
    ASSERT_TRUE(page);
    EXPECT_EQ(page->status, forbidden);
    EXPECT_FALSE(Holds(page->body, "<html"));

    const httplib::Result services = client.Get("/api/services", headers);
    ASSERT_TRUE(services);
    EXPECT_EQ(services->status, forbidden);
}

TEST(WebGatewayTest, ServicesAnswerIsUnavailableBeforeTheFirstReport)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result result = client.Get("/api/services");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, service_unavailable);
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");
}

TEST(WebGatewayTest, ServicesAnswerHoldsTheNewestReport)
{
    const FakeManager manager{{Record("steady", tepegoz::RuntimeState::Running, 100),
                               Record("idle", tepegoz::RuntimeState::Stopped, 0)}};
    web_gateway::WebGateway gateway{SettingsFor(manager.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);

    const httplib::Result result = ServicesOnceReported(gateway.Port());
    ASSERT_TRUE(result);
    ASSERT_EQ(result->status, ok);
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");
    EXPECT_TRUE(Holds(result->body, "\"name\":\"steady\"")) << result->body;
    EXPECT_TRUE(Holds(result->body, "\"state\":\"Running\"")) << result->body;
    EXPECT_TRUE(Holds(result->body, "\"pid\":100")) << result->body;
    EXPECT_TRUE(Holds(result->body, "\"name\":\"idle\"")) << result->body;
    EXPECT_TRUE(Holds(result->body, "\"state\":\"Stopped\"")) << result->body;
}

TEST(WebGatewayTest, StreamSendsEachReport)
{
    const FakeManager manager{{Record("steady", tepegoz::RuntimeState::Running, 100)}};
    web_gateway::WebGateway gateway{SettingsFor(manager.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(ServicesOnceReported(gateway.Port()));

    // Two reports: the one the gateway had, and one that came while the stream was open.
    const std::string text = ReadStream(gateway.Port(), "\n\nevent: report\ndata: {\"machine\"");
    EXPECT_TRUE(text.starts_with("retry: 2000\nevent: report\ndata: {\"machine\"")) << text;
    EXPECT_TRUE(Holds(text, "\"name\":\"steady\"")) << text;
    EXPECT_TRUE(Holds(text, "\n\nevent: report\ndata: {\"machine\"")) << text;
}

TEST(WebGatewayTest, StreamSaysThatNoReportHasCome)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    const std::string text = ReadStream(gateway.Port(), "\n\n");
    EXPECT_EQ(text, "retry: 2000\nevent: quiet\ndata: {\"sinceMs\":null}\n\n");
}

TEST(WebGatewayTest, StreamSaysHowLongTheManagerHasBeenQuiet)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    int port = 0;
    {
        const FakeManager manager{{Record("steady", tepegoz::RuntimeState::Running, 100)}};
        web_gateway::Settings settings = SettingsFor(manager.endpoint);
        gateway = web_gateway::WebGateway{settings};
        ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
        port = gateway.Port();
        ASSERT_TRUE(ServicesOnceReported(port));
    }

    // The manager has gone: the stream gives the last report, then how long ago it came.
    const std::string text = ReadStream(port, "event: quiet\ndata: {\"sinceMs\":");
    EXPECT_TRUE(Holds(text, "event: report\n")) << text;
    EXPECT_TRUE(Holds(text, "event: quiet\ndata: {\"sinceMs\":")) << text;
    EXPECT_FALSE(Holds(text, "\"sinceMs\":null")) << text;
}

TEST(WebGatewayTest, StreamBeyondTheLimitIsRefusedUntilOneCloses)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    const int port = gateway.Port();

    std::atomic<bool> hold{true};
    std::atomic<int> open{0};
    std::vector<std::thread> readers{};
    for (int i = 0; i < web_gateway::max_streams; ++i)
    {
        readers.emplace_back([&hold, &open, port]
            {
                httplib::Client client{loopback, port};
                bool counted = false;
                (void)client.Get("/api/events", [&hold, &open, &counted](const char*, std::size_t)
                    {
                        if (!counted)
                        {
                            counted = true;
                            ++open;
                        }
                        return hold.load();
                    });
            });
    }

    const Clock::time_point opened = Clock::now() + answer_timeout;
    while (open < web_gateway::max_streams && Clock::now() < opened)
    {
        std::this_thread::sleep_for(ask_again_after);
    }
    EXPECT_EQ(open, web_gateway::max_streams);
    EXPECT_EQ(StreamStatus(port), service_unavailable);

    // An ordinary request is still answered while every stream is open.
    httplib::Client client{loopback, port};
    const httplib::Result page = client.Get("/");
    ASSERT_TRUE(page);
    EXPECT_EQ(page->status, ok);

    hold = false;
    for (std::thread& reader : readers)
    {
        reader.join();
    }

    const Clock::time_point closed = Clock::now() + stream_close_timeout;
    int status = StreamStatus(port);
    while (status != ok && Clock::now() < closed)
    {
        std::this_thread::sleep_for(ask_again_after);
        status = StreamStatus(port);
    }
    EXPECT_EQ(status, ok);
}

TEST(WebGatewayTest, StopEndsAnOpenStream)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    const int port = gateway.Port();

    std::atomic<bool> opened{false};
    std::thread reader{[&opened, port]
        {
            httplib::Client client{loopback, port};
            (void)client.Get("/api/events", [&opened](const char*, std::size_t)
                {
                    opened = true;
                    return true;
                });
        }};
    const Clock::time_point deadline = Clock::now() + answer_timeout;
    while (!opened && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(ask_again_after);
    }
    EXPECT_TRUE(opened);

    const Clock::time_point before = Clock::now();
    gateway.Stop();
    reader.join();
    EXPECT_LT(Clock::now() - before, std::chrono::seconds{3});
    EXPECT_EQ(gateway.Port(), 0);
}

TEST(WebGatewayTest, StopBeforeStartDoesNothing)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    gateway.Stop();
    EXPECT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
}
