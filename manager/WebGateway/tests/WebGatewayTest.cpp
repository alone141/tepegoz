#include <gtest/gtest.h>

#include "WebGateway.hpp"
#include "ConfigSection.hpp"
#include "GatewayTestSupport.hpp"
#include "RuntimeHealth.hpp"
#include "StatusTable.hpp"
#include "TepegozCommands.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <httplib.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{

using Clock = std::chrono::steady_clock;
using gateway_test::BrokerAnswer;
using gateway_test::CommandFixture;
using gateway_test::FakeManager;
using gateway_test::Holds;
using gateway_test::ReadStream;
using gateway_test::Record;
using gateway_test::Sample;
using gateway_test::ServicesOnceReported;
using gateway_test::SettingsFor;
using gateway_test::StreamStatus;
using gateway_test::WithUser;
using gateway_test::answer_timeout;
using gateway_test::ask_again_after;
using gateway_test::bad_request;
using gateway_test::decoded_user;
using gateway_test::encoded_user;
using gateway_test::forbidden;
using gateway_test::gateway_timeout;
using gateway_test::loopback;
using gateway_test::nanoseconds_per_second;
using gateway_test::no_manager;
using gateway_test::not_found;
using gateway_test::ok;
using gateway_test::service_unavailable;
using gateway_test::stream_close_timeout;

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

std::string MachineName()
{
    char name[256]{};
    ::gethostname(name, sizeof(name) - 1);
    return std::string{name};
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
    EXPECT_TRUE(Holds(json, "\"memoryBytes\":67108864")) << json;
    EXPECT_TRUE(Holds(json, "\"restarts\":0")) << json;
    EXPECT_TRUE(Holds(json, "\"text\":{\"pid\":\"100\",\"uptime\":\"01:30\"")) << json;
    EXPECT_TRUE(Holds(json, "\"memory\":\"64.0 MB\"")) << json;
}

TEST(WebGatewayTest, ServicesJsonHasNoCpuFigureBeforeASecondReport)
{
    status_table::StatusTable table{};
    table.Update({Sample("steady", status_table::ServiceState::Running, 100)});
    const std::string json = web_gateway::ServicesJson(table, "host");
    EXPECT_TRUE(Holds(json, "\"cpuPercent\":null")) << json;
    EXPECT_TRUE(Holds(json, "\"cpu\":null")) << json;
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
    EXPECT_TRUE(Holds(json, "\"cpu\":\"50.0\"")) << json;
}

TEST(WebGatewayTest, ServicesJsonOfStoppedServiceHasNoValues)
{
    status_table::StatusTable table{};
    table.Update({Sample("idle", status_table::ServiceState::Stopped, 0)});
    const std::string json = web_gateway::ServicesJson(table, "host");
    EXPECT_TRUE(Holds(json, "\"alive\":false")) << json;
    EXPECT_TRUE(Holds(json, "\"pid\":null")) << json;
    EXPECT_TRUE(Holds(json, "\"memoryBytes\":null")) << json;
    EXPECT_TRUE(Holds(json, "\"text\":{\"pid\":null,\"uptime\":null,\"cpu\":null,\"memory\":null")) << json;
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

TEST(WebGatewayTest, HostNamesOfLoopbackAreThisMachinesOwn)
{
    const std::vector<std::string> names = web_gateway::HostNames("127.0.0.1", {});
    EXPECT_EQ(names, (std::vector<std::string>{"localhost", "127.0.0.1", "[::1]"}));
}

TEST(WebGatewayTest, HostNamesHoldTheListenAddressAndTheExtraNames)
{
    const std::vector<std::string> names = web_gateway::HostNames("192.168.1.20", {"box.example", "fe80::1"});
    EXPECT_EQ(names, (std::vector<std::string>{"localhost", "127.0.0.1", "[::1]", "192.168.1.20", "box.example",
                                               "[fe80::1]"}));
}

TEST(WebGatewayTest, HostNamesOnEveryAddressHoldTheMachinesName)
{
    const std::vector<std::string> names = web_gateway::HostNames("0.0.0.0", {});
    EXPECT_NE(std::find(names.begin(), names.end(), MachineName()), names.end());
}

// The full name a browser on another machine may use: what DNS gives the machine's own addresses. Where DNS has no
// name for them, as on a machine off any network, there is nothing to find, and the test has nothing to check.
TEST(WebGatewayTest, HostNamesOnEveryAddressHoldTheNamesDnsGivesItsAddresses)
{
    const std::vector<std::string> names = web_gateway::HostNames("0.0.0.0", {});
    ifaddrs* list = nullptr;
    ASSERT_EQ(::getifaddrs(&list), 0);
    for (const ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next)
    {
        if (entry->ifa_addr == nullptr || entry->ifa_addr->sa_family != AF_INET)
        {
            continue;
        }

        // Loopback, 127.0.0.0/8, is left out, as the gateway leaves it out.
        constexpr std::uint32_t loopback_network = 127;
        const sockaddr_in* address = reinterpret_cast<const sockaddr_in*>(entry->ifa_addr);
        char host[NI_MAXHOST]{};
        if ((ntohl(address->sin_addr.s_addr) >> 24) == loopback_network ||
            ::getnameinfo(entry->ifa_addr, sizeof(sockaddr_in), host, sizeof(host), nullptr, 0, NI_NAMEREQD) != 0)
        {
            continue;
        }

        EXPECT_TRUE(web_gateway::IsOwnHost(std::string{host} + ":6672", names)) << host;
    }
    ::freeifaddrs(list);
}

TEST(WebGatewayTest, IsOwnHostAcceptsAKnownNameWithThePort)
{
    const std::vector<std::string> names = web_gateway::HostNames("192.168.1.20", {});
    EXPECT_TRUE(web_gateway::IsOwnHost("localhost:6672", names));
    EXPECT_TRUE(web_gateway::IsOwnHost("LocalHost:6672", names));
    EXPECT_TRUE(web_gateway::IsOwnHost("127.0.0.1:6672", names));
    EXPECT_TRUE(web_gateway::IsOwnHost("[::1]:6672", names));
    EXPECT_TRUE(web_gateway::IsOwnHost("192.168.1.20:6672", names));
}

TEST(WebGatewayTest, IsOwnHostAcceptsAKnownNameOnAnyPortOrNone)
{
    // Through a port forward, an SSH tunnel or NAT the browser names another port.
    const std::vector<std::string> names = web_gateway::HostNames("127.0.0.1", {});
    EXPECT_TRUE(web_gateway::IsOwnHost("127.0.0.1:16672", names));
    EXPECT_TRUE(web_gateway::IsOwnHost("localhost:80", names));
    EXPECT_TRUE(web_gateway::IsOwnHost("localhost:65535", names));
    EXPECT_TRUE(web_gateway::IsOwnHost("localhost", names));
    EXPECT_TRUE(web_gateway::IsOwnHost("[::1]", names));
}

TEST(WebGatewayTest, IsOwnHostRefusesAnotherName)
{
    const std::vector<std::string> names = web_gateway::HostNames("127.0.0.1", {});
    EXPECT_FALSE(web_gateway::IsOwnHost("evil.example:6672", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("evil.example", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("192.168.1.20:6672", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("localhost.evil.example:6672", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("[::2]:6672", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("", names));
    EXPECT_FALSE(web_gateway::IsOwnHost(":6672", names));
}

TEST(WebGatewayTest, IsOwnHostRefusesAMalformedPort)
{
    const std::vector<std::string> names = web_gateway::HostNames("127.0.0.1", {});
    EXPECT_FALSE(web_gateway::IsOwnHost("localhost:", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("localhost:http", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("localhost:6672:1", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("localhost:65536", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("localhost:123456", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("[::1]6672", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("[::1", names));
    EXPECT_FALSE(web_gateway::IsOwnHost("::1", names));
}

TEST(WebGatewayTest, IsOwnOriginIsTheHostWithItsPort)
{
    EXPECT_TRUE(web_gateway::IsOwnOrigin("http://localhost:6672", "localhost:6672"));
    EXPECT_TRUE(web_gateway::IsOwnOrigin("http://127.0.0.1:16672", "127.0.0.1:16672"));
    EXPECT_TRUE(web_gateway::IsOwnOrigin("http://[::1]:6672", "[::1]:6672"));
    EXPECT_TRUE(web_gateway::IsOwnOrigin("HTTP://LocalHost:6672", "localhost:6672"));
    EXPECT_TRUE(web_gateway::IsOwnOrigin("http://localhost", "localhost"));
}

TEST(WebGatewayTest, IsOwnOriginRefusesAnotherPortSchemeOrName)
{
    EXPECT_FALSE(web_gateway::IsOwnOrigin("http://localhost:8080", "localhost:6672"));
    EXPECT_FALSE(web_gateway::IsOwnOrigin("http://localhost", "localhost:6672"));
    EXPECT_FALSE(web_gateway::IsOwnOrigin("https://localhost:6672", "localhost:6672"));
    EXPECT_FALSE(web_gateway::IsOwnOrigin("http://127.0.0.1:6672", "localhost:6672"));
    EXPECT_FALSE(web_gateway::IsOwnOrigin("http://localhost:6672/", "localhost:6672"));
    EXPECT_FALSE(web_gateway::IsOwnOrigin("null", "localhost:6672"));
    EXPECT_FALSE(web_gateway::IsOwnOrigin("http://", ""));
}

TEST(WebGatewayTest, ReadUserDecodesThePercentEncoding)
{
    std::string user{};
    EXPECT_EQ(web_gateway::ReadUser(encoded_user, user), web_gateway::UserCode::Ok);
    EXPECT_EQ(user, decoded_user);
}

TEST(WebGatewayTest, ReadUserDropsBlanksAround)
{
    std::string user{};
    EXPECT_EQ(web_gateway::ReadUser("%20Ali%20", user), web_gateway::UserCode::Ok);
    EXPECT_EQ(user, "Ali");
}

TEST(WebGatewayTest, ReadUserWithoutANameIsMissing)
{
    std::string user{"kept"};
    EXPECT_EQ(web_gateway::ReadUser("", user), web_gateway::UserCode::Missing);
    EXPECT_EQ(web_gateway::ReadUser("%20%20", user), web_gateway::UserCode::Missing);
    EXPECT_EQ(user, "kept");
}

TEST(WebGatewayTest, ReadUserRefusesBadEncodingAndControlCharacters)
{
    std::string user{};
    EXPECT_EQ(web_gateway::ReadUser("Ali%2", user), web_gateway::UserCode::Malformed);
    EXPECT_EQ(web_gateway::ReadUser("Ali%zz", user), web_gateway::UserCode::Malformed);
    EXPECT_EQ(web_gateway::ReadUser("%FF", user), web_gateway::UserCode::Malformed);
    EXPECT_EQ(web_gateway::ReadUser("%C0%AF", user), web_gateway::UserCode::Malformed);
    EXPECT_EQ(web_gateway::ReadUser("A%0Ali", user), web_gateway::UserCode::Malformed);
    EXPECT_EQ(web_gateway::ReadUser("A%C2%85li", user), web_gateway::UserCode::Malformed);
}

TEST(WebGatewayTest, ReadUserRefusesANameTooLong)
{
    std::string user{};
    const std::string longest(web_gateway::max_user_bytes, 'a');
    EXPECT_EQ(web_gateway::ReadUser(longest, user), web_gateway::UserCode::Ok);
    EXPECT_EQ(web_gateway::ReadUser(longest + "a", user), web_gateway::UserCode::TooLong);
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
    EXPECT_TRUE(Holds(page->body, "<script src=\"app.js\"></script>"));

    for (const std::string& script : {"/app.js", "/services.js", "/activity.js"})
    {
        const httplib::Result file = client.Get(script);
        ASSERT_TRUE(file) << script;
        EXPECT_EQ(file->status, ok) << script;
        EXPECT_EQ(file->get_header_value("Content-Type"), "text/javascript; charset=utf-8") << script;
    }

    const httplib::Result app = client.Get("/app.js");
    ASSERT_TRUE(app);
    EXPECT_TRUE(Holds(app->body, "new EventSource('api/events')"));

    const httplib::Result style = client.Get("/goz.css");
    ASSERT_TRUE(style);
    EXPECT_EQ(style->status, ok);
    EXPECT_EQ(style->get_header_value("Content-Type"), "text/css; charset=utf-8");
}

TEST(WebGatewayTest, ServesGozMarkFromTheGui)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};

    const httplib::Result mark = client.Get("/goz.svg");
    ASSERT_TRUE(mark);
    EXPECT_EQ(mark->status, ok);
    EXPECT_EQ(mark->get_header_value("Content-Type"), "image/svg+xml");
    EXPECT_TRUE(Holds(mark->body, "<title>Göz</title>"));

    const httplib::Result page = client.Get("/");
    ASSERT_TRUE(page);
    EXPECT_TRUE(Holds(page->body, "<link rel=\"icon\" type=\"image/svg+xml\" href=\"goz.svg\">"));
    EXPECT_TRUE(Holds(page->body, "<img class=\"mark\" src=\"goz.svg\""));

    // The eye the header shows while no service runs, and the script that blinks between the two.
    const httplib::Result asleep = client.Get("/goz-asleep.svg");
    ASSERT_TRUE(asleep);
    EXPECT_EQ(asleep->status, ok);
    EXPECT_EQ(asleep->get_header_value("Content-Type"), "image/svg+xml");
    EXPECT_TRUE(Holds(page->body, "<script src=\"eye.js\"></script>")) << page->body;
    const httplib::Result eye = client.Get("/eye.js");
    ASSERT_TRUE(eye);
    EXPECT_EQ(eye->status, ok);
    EXPECT_TRUE(Holds(eye->body, "readSvg('goz-asleep.svg')")) << eye->body;
}

TEST(WebGatewayTest, UnknownPathIsNotFound)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result result = client.Get("/etc/passwd");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, not_found);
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
    // It says why, which names the page answers to, and how to add one.
    EXPECT_TRUE(Holds(page->body, "does not answer to the name \"evil.example:")) << page->body;
    EXPECT_TRUE(Holds(page->body, "\n  localhost\n")) << page->body;
    EXPECT_TRUE(Holds(page->body, "Hosts under Tepegoz: Web")) << page->body;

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
        gateway = web_gateway::WebGateway{SettingsFor(manager.endpoint)};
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
    const int openAtOnce = open;
    const int beyondLimit = StreamStatus(port);

    // An ordinary request is still answered while every stream is open.
    httplib::Client client{loopback, port};
    const httplib::Result page = client.Get("/");
    const int pageStatus = page ? page->status : 0;

    // Before any check: a check that ends the test would leave the readers running, which aborts the program.
    hold = false;
    for (std::thread& reader : readers)
    {
        reader.join();
    }
    EXPECT_EQ(openAtOnce, web_gateway::max_streams);
    EXPECT_EQ(beyondLimit, service_unavailable);
    EXPECT_EQ(pageStatus, ok) << httplib::to_string(page.error());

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

TEST(WebGatewayTest, RequestThatChangesSomethingWithoutANameIsRefused)
{
    CommandFixture fixture{BrokerAnswer::Accept};
    ASSERT_TRUE(fixture.Started());
    const httplib::Result result = fixture.Post("/api/services/steady/start", httplib::Headers{});
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, bad_request);
    EXPECT_TRUE(Holds(result->body, "Give your name")) << result->body;
    EXPECT_TRUE(fixture.broker.Received().empty());
}

TEST(WebGatewayTest, RequestFromAnotherSiteIsRefused)
{
    CommandFixture fixture{BrokerAnswer::Accept};
    ASSERT_TRUE(fixture.Started());
    httplib::Headers headers = WithUser();
    headers.emplace("Origin", "http://evil.example");
    const httplib::Result result = fixture.Post("/api/services/steady/start", headers);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, forbidden);
    EXPECT_TRUE(fixture.broker.Received().empty());
}

TEST(WebGatewayTest, RequestFromThePagesOwnOriginIsAnswered)
{
    CommandFixture fixture{BrokerAnswer::Accept};
    ASSERT_TRUE(fixture.Started());
    // As a browser that opened http://localhost:PORT/ sends it.
    const std::string host = "localhost:" + std::to_string(fixture.gateway.Port());
    httplib::Headers headers = WithUser();
    headers.emplace("Host", host);
    headers.emplace("Origin", "http://" + host);
    const httplib::Result result = fixture.Post("/api/services/steady/stop", headers);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, ok) << result->body;
}

TEST(WebGatewayTest, RequestThroughAForwardedPortIsAnswered)
{
    CommandFixture fixture{BrokerAnswer::Accept};
    ASSERT_TRUE(fixture.Started());
    // A browser that reaches the page through a port forward names the forward's port in Host and in Origin.
    httplib::Headers headers = WithUser();
    headers.emplace("Host", "127.0.0.1:16672");
    headers.emplace("Origin", "http://127.0.0.1:16672");

    httplib::Client client{loopback, fixture.gateway.Port()};
    const httplib::Result page = client.Get("/", headers);
    ASSERT_TRUE(page);
    EXPECT_EQ(page->status, ok) << page->body;

    const httplib::Result result = fixture.Post("/api/services/steady/stop", headers);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, ok) << result->body;
}

TEST(WebGatewayTest, RequestFromAnotherPortOfThisMachineIsRefused)
{
    CommandFixture fixture{BrokerAnswer::Accept};
    ASSERT_TRUE(fixture.Started());
    // A page served by another program on this machine: the name is the gateway's own, the port is not.
    httplib::Headers headers = WithUser();
    headers.emplace("Host", "127.0.0.1:" + std::to_string(fixture.gateway.Port()));
    headers.emplace("Origin", "http://127.0.0.1:8080");
    const httplib::Result result = fixture.Post("/api/services/steady/start", headers);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, forbidden);
    EXPECT_TRUE(fixture.broker.Received().empty());
}

TEST(WebGatewayTest, CommandGoesToTheManagerAsWebAndIsRecordedWithTheName)
{
    CommandFixture fixture{BrokerAnswer::Accept};
    ASSERT_TRUE(fixture.Started());
    const httplib::Result result = fixture.Post("/api/services/steady/restart");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, ok) << result->body;
    EXPECT_TRUE(Holds(result->body, "\"outcome\":\"accepted\"")) << result->body;

    // WEB, not Göz's GUI, so the two never take each other's connection over.
    const int restart = static_cast<int>(tepegoz::CommandCode::RestartService);
    EXPECT_EQ(fixture.broker.Received(), (std::vector<std::string>{"WEB " + std::to_string(restart) + " steady"}));

    httplib::Client client{loopback, fixture.gateway.Port()};
    const httplib::Result actions = client.Get("/api/actions");
    ASSERT_TRUE(actions);
    EXPECT_TRUE(Holds(actions->body, std::string{"\"user\":\""} + decoded_user + "\"")) << actions->body;
    EXPECT_TRUE(Holds(actions->body, "\"address\":\"127.0.0.1\"")) << actions->body;
    EXPECT_TRUE(Holds(actions->body, "\"what\":\"restart steady\"")) << actions->body;
    EXPECT_TRUE(Holds(actions->body, "\"outcome\":\"accepted by the manager\"")) << actions->body;
}

TEST(WebGatewayTest, CommandsFromSeveralBrowsersAtOnceEachGetTheirAnswer)
{
    constexpr int browsers = 4;
    CommandFixture fixture{BrokerAnswer::Accept};
    ASSERT_TRUE(fixture.Started());

    // Each command waits for the one before, instead of taking the identity, and its answer, over from it.
    std::vector<int> statuses(browsers, 0);
    std::vector<std::string> bodies(browsers);
    std::vector<std::thread> threads{};
    for (int i = 0; i < browsers; ++i)
    {
        threads.emplace_back([&fixture, &statuses, &bodies, i]
            {
                const httplib::Result result = fixture.Post("/api/services/steady/start");
                statuses[i] = result ? result->status : 0;
                bodies[i] = result ? result->body : httplib::to_string(result.error());
            });
    }
    for (std::thread& thread : threads)
    {
        thread.join();
    }

    for (int i = 0; i < browsers; ++i)
    {
        EXPECT_EQ(statuses[i], ok) << bodies[i];
        EXPECT_TRUE(Holds(bodies[i], "\"outcome\":\"accepted\"")) << bodies[i];
    }
    EXPECT_EQ(fixture.broker.Received().size(), static_cast<std::size_t>(browsers));
}

TEST(WebGatewayTest, RefusedCommandSaysSo)
{
    CommandFixture fixture{BrokerAnswer::Refuse};
    ASSERT_TRUE(fixture.Started());
    const httplib::Result result = fixture.Post("/api/services/idle/start");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, ok);
    EXPECT_TRUE(Holds(result->body, "\"outcome\":\"refused\"")) << result->body;
}

TEST(WebGatewayTest, CommandWithoutAnAnswerSaysSo)
{
    CommandFixture fixture{BrokerAnswer::Silent};
    ASSERT_TRUE(fixture.Started());
    const httplib::Result result = fixture.Post("/api/services/steady/stop");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, gateway_timeout);
    EXPECT_TRUE(Holds(result->body, "\"outcome\":\"noAnswer\"")) << result->body;
    EXPECT_EQ(fixture.broker.Received().size(), 1U);
}

TEST(WebGatewayTest, CommandWithoutABrokerIsNotSent)
{
    const FakeManager manager{{Record("steady", tepegoz::RuntimeState::Running, 100)}};
    web_gateway::WebGateway gateway{SettingsFor(manager.endpoint, no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(ServicesOnceReported(gateway.Port()));
    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result result = client.Post("/api/services/steady/start", WithUser());
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, service_unavailable);
    EXPECT_TRUE(Holds(result->body, "\"outcome\":\"notSent\"")) << result->body;
}

TEST(WebGatewayTest, CommandForAServiceNotReportedIsNotSent)
{
    CommandFixture fixture{BrokerAnswer::Accept};
    ASSERT_TRUE(fixture.Started());
    for (const std::string& name : {"nosuch", "all"})
    {
        const httplib::Result result = fixture.Post("/api/services/" + name + "/start");
        ASSERT_TRUE(result) << name;
        EXPECT_EQ(result->status, not_found) << name;
    }
    EXPECT_TRUE(fixture.broker.Received().empty());
}

TEST(WebGatewayTest, UnknownCommandIsNotFound)
{
    CommandFixture fixture{BrokerAnswer::Accept};
    ASSERT_TRUE(fixture.Started());
    const httplib::Result result = fixture.Post("/api/services/steady/disable");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, not_found);
    EXPECT_TRUE(fixture.broker.Received().empty());
}

TEST(WebGatewayTest, StreamSendsTheActions)
{
    CommandFixture fixture{BrokerAnswer::Accept};
    ASSERT_TRUE(fixture.Started());
    ASSERT_TRUE(fixture.Post("/api/services/steady/stop"));
    const std::string text = ReadStream(fixture.gateway.Port(), "\"what\":\"stop steady\"");
    EXPECT_TRUE(Holds(text, "event: actions\ndata: [{\"sequence\":1,")) << text;
    EXPECT_TRUE(Holds(text, "\"what\":\"stop steady\"")) << text;
}
