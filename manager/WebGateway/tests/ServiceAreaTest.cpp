#include <gtest/gtest.h>

#include "ServiceHistory.hpp"
#include "ConfigSection.hpp"
#include "GatewayTestSupport.hpp"
#include "RuntimeHealth.hpp"
#include "StatusTable.hpp"
#include "WebGateway.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <httplib.h>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

using Clock = std::chrono::steady_clock;
using gateway_test::FakeManager;
using gateway_test::Holds;
using gateway_test::Record;
using gateway_test::Sample;
using gateway_test::ServicesOnceReported;
using gateway_test::SettingsFor;
using gateway_test::answer_timeout;
using gateway_test::ask_again_after;
using gateway_test::bad_request;
using gateway_test::loopback;
using gateway_test::megabyte;
using gateway_test::nanoseconds_per_second;
using gateway_test::no_manager;
using gateway_test::not_found;
using gateway_test::ok;
using web_gateway::HistorySample;
using web_gateway::ServiceHistory;

constexpr Clock::time_point start{};
constexpr std::chrono::milliseconds report_period{500};
constexpr std::chrono::milliseconds short_span{1000};
constexpr std::int64_t nanoseconds_per_millisecond = 1000000;
constexpr std::string_view sample_key = "\"ageMs\":";

// A running service whose memory tells the samples apart.
status_table::ServiceSample Running(const std::string& name, std::uint64_t megabytes)
{
    status_table::ServiceSample sample = Sample(name, status_table::ServiceState::Running, 100);
    sample.memoryBytes = megabytes * megabyte;
    return sample;
}

// As the gateway does: the table takes the report, then the history takes the table.
void Take(status_table::StatusTable& table, ServiceHistory& history,
          const std::vector<status_table::ServiceSample>& report, Clock::time_point when)
{
    table.Update(report);
    history.Add(table, when);
}

std::vector<std::uint64_t> MemoryInMegabytes(const std::vector<HistorySample>& samples)
{
    std::vector<std::uint64_t> out{};
    for (const HistorySample& sample : samples)
    {
        out.push_back(sample.memoryBytes.value_or(0) / megabyte);
    }
    return out;
}

std::size_t Count(std::string_view text, std::string_view part)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(part); at != std::string_view::npos; at = text.find(part, at + part.size()))
    {
        ++count;
    }
    return count;
}

// Asks for a service's history until it has at least count samples, or answer_timeout passes; giving up is a test
// failure. Returns the last answer.
httplib::Result HistoryWithSamples(int port, const std::string& name, std::size_t count)
{
    httplib::Client client{loopback, port};
    const Clock::time_point deadline = Clock::now() + answer_timeout;
    while (true)
    {
        httplib::Result result = client.Get("/api/history?name=" + name);
        if (result && result->status == ok && Count(result->body, sample_key) >= count)
        {
            return result;
        }

        if (Clock::now() > deadline)
        {
            ADD_FAILURE() << "No history of " << count << " samples of " << name << " within "
                          << answer_timeout.count() << " s; the last answer: "
                          << (result ? result->body : httplib::to_string(result.error()));
            return result;
        }

        std::this_thread::sleep_for(ask_again_after);
    }
}

} // namespace

TEST(ServiceHistoryTest, KeepsEachReportOldestFirst)
{
    status_table::StatusTable table{};
    ServiceHistory history{};
    Take(table, history, {Running("steady", 1)}, start);
    Take(table, history, {Running("steady", 2)}, start + report_period);
    Take(table, history, {Running("steady", 3)}, start + 2 * report_period);

    const std::vector<HistorySample> samples = history.Samples("steady", start + 2 * report_period);
    EXPECT_EQ(MemoryInMegabytes(samples), (std::vector<std::uint64_t>{1, 2, 3}));
    ASSERT_EQ(samples.size(), 3U);
    EXPECT_EQ(samples[0].takenAt, start);
    EXPECT_EQ(samples[2].takenAt, start + 2 * report_period);
}

TEST(ServiceHistoryTest, KeepsAtMostTheLimitAndDropsTheOldest)
{
    status_table::StatusTable table{};
    ServiceHistory history{3, web_gateway::history_span};
    for (std::uint64_t i = 1; i <= 5; ++i)
    {
        Take(table, history, {Running("steady", i)}, start + static_cast<int>(i) * report_period);
    }

    EXPECT_EQ(MemoryInMegabytes(history.Samples("steady", start + 5 * report_period)),
              (std::vector<std::uint64_t>{3, 4, 5}));
}

TEST(ServiceHistoryTest, LimitOfZeroKeepsNoSampleButKnowsTheService)
{
    status_table::StatusTable table{};
    ServiceHistory history{0, web_gateway::history_span};
    Take(table, history, {Running("steady", 1)}, start);
    Take(table, history, {Running("steady", 2)}, start + report_period);
    EXPECT_EQ(history.Json("steady", start + report_period), "{\"name\":\"steady\",\"samples\":[]}");
}

TEST(ServiceHistoryTest, DefaultLimitIsFifteenMinutesOfReports)
{
    EXPECT_EQ(web_gateway::max_history_samples,
              static_cast<std::size_t>(web_gateway::history_span / report_period));

    // Faster than the manager reports, so that the limit and not the span bounds them.
    status_table::StatusTable table{};
    ServiceHistory history{};
    const std::uint64_t reports = web_gateway::max_history_samples + 100;
    for (std::uint64_t i = 1; i <= reports; ++i)
    {
        Take(table, history, {Running("steady", i)}, start + std::chrono::milliseconds{100 * i});
    }

    const std::vector<HistorySample> samples = history.Samples("steady", start + std::chrono::milliseconds{100 * reports});
    ASSERT_EQ(samples.size(), web_gateway::max_history_samples);
    EXPECT_EQ(samples.front().memoryBytes, 101 * megabyte);
    EXPECT_EQ(samples.back().memoryBytes, reports * megabyte);
}

TEST(ServiceHistoryTest, DropsSamplesOlderThanTheSpan)
{
    status_table::StatusTable table{};
    ServiceHistory history{web_gateway::max_history_samples, short_span};
    Take(table, history, {Running("steady", 1)}, start);
    Take(table, history, {Running("steady", 2)}, start + std::chrono::milliseconds{600});
    Take(table, history, {Running("steady", 3)}, start + std::chrono::milliseconds{1200});

    EXPECT_EQ(MemoryInMegabytes(history.Samples("steady", start + std::chrono::milliseconds{1200})),
              (std::vector<std::uint64_t>{2, 3}));
}

TEST(ServiceHistoryTest, SamplesOlderThanTheSpanAreLeftOutWhenNoReportComes)
{
    status_table::StatusTable table{};
    ServiceHistory history{web_gateway::max_history_samples, short_span};
    Take(table, history, {Running("steady", 1)}, start);
    Take(table, history, {Running("steady", 2)}, start + std::chrono::milliseconds{600});

    EXPECT_EQ(MemoryInMegabytes(history.Samples("steady", start + std::chrono::milliseconds{1500})),
              (std::vector<std::uint64_t>{2}));
    EXPECT_TRUE(history.Samples("steady", start + std::chrono::seconds{5}).empty());
    EXPECT_EQ(history.Json("steady", start + std::chrono::seconds{5}), "{\"name\":\"steady\",\"samples\":[]}");
}

TEST(ServiceHistoryTest, ForgetsAServiceThatLeftTheReports)
{
    status_table::StatusTable table{};
    ServiceHistory history{};
    Take(table, history, {Running("steady", 1), Running("gone", 1)}, start);
    Take(table, history, {Running("steady", 2)}, start + report_period);

    EXPECT_EQ(history.Samples("steady", start + report_period).size(), 2U);
    EXPECT_TRUE(history.Samples("gone", start + report_period).empty());
    EXPECT_FALSE(history.Json("gone", start + report_period).has_value());

    // Back in the reports, it starts again from nothing.
    Take(table, history, {Running("steady", 3), Running("gone", 3)}, start + 2 * report_period);
    EXPECT_EQ(MemoryInMegabytes(history.Samples("gone", start + 2 * report_period)), (std::vector<std::uint64_t>{3}));
}

TEST(ServiceHistoryTest, SampleHoldsTheFiguresOfTheReport)
{
    status_table::StatusTable table{};
    ServiceHistory history{};
    status_table::ServiceSample sample = Sample("steady", status_table::ServiceState::Running, 100);
    sample.gpuState = status_table::GpuState::Sampled;
    sample.gpuPercent = 40;
    sample.vramBytes = 512 * megabyte;
    Take(table, history, {sample}, start);
    // Half a second of CPU time in one second.
    sample.cpuUsec += 500000;
    sample.snapshotNs += nanoseconds_per_second;
    Take(table, history, {sample}, start + std::chrono::seconds{1});

    const std::vector<HistorySample> samples = history.Samples("steady", start + std::chrono::seconds{1});
    ASSERT_EQ(samples.size(), 2U);
    EXPECT_FALSE(samples[0].cpuPercent.has_value());
    const HistorySample& newest = samples[1];
    EXPECT_EQ(newest.state, status_table::ServiceState::Running);
    EXPECT_EQ(newest.snapshotMs, sample.snapshotNs / nanoseconds_per_millisecond);
    ASSERT_TRUE(newest.cpuPercent.has_value());
    EXPECT_DOUBLE_EQ(newest.cpuPercent.value(), 50.0);
    EXPECT_EQ(newest.memoryBytes, 64 * megabyte);
    EXPECT_EQ(newest.gpuPercent, 40);
    EXPECT_EQ(newest.vramBytes, 512 * megabyte);
}

TEST(ServiceHistoryTest, StoppedServiceHasAStateAndNoFigures)
{
    status_table::StatusTable table{};
    ServiceHistory history{};
    status_table::ServiceSample sample = Sample("idle", status_table::ServiceState::Stopped, 0);
    sample.gpuState = status_table::GpuState::Sampled;
    Take(table, history, {sample}, start);

    const std::vector<HistorySample> samples = history.Samples("idle", start);
    ASSERT_EQ(samples.size(), 1U);
    EXPECT_EQ(samples[0].state, status_table::ServiceState::Stopped);
    EXPECT_FALSE(samples[0].cpuPercent.has_value());
    EXPECT_FALSE(samples[0].memoryBytes.has_value());
    EXPECT_FALSE(samples[0].gpuPercent.has_value());
    EXPECT_FALSE(samples[0].vramBytes.has_value());
}

TEST(ServiceHistoryTest, UnknownGpuPercentHasNoFigureWhileVramHasOne)
{
    status_table::StatusTable table{};
    ServiceHistory history{};
    status_table::ServiceSample sample = Sample("steady", status_table::ServiceState::Running, 100);
    sample.gpuState = status_table::GpuState::Sampled;
    sample.vramBytes = 256 * megabyte;
    Take(table, history, {sample}, start);

    const std::vector<HistorySample> samples = history.Samples("steady", start);
    ASSERT_EQ(samples.size(), 1U);
    EXPECT_FALSE(samples[0].gpuPercent.has_value());
    EXPECT_EQ(samples[0].vramBytes, 256 * megabyte);
}

TEST(ServiceHistoryTest, JsonGivesEachSampleItsAgeOldestFirst)
{
    status_table::StatusTable table{};
    ServiceHistory history{};
    Take(table, history, {Running("steady", 1)}, start);
    Take(table, history, {Running("steady", 2)}, start + report_period);

    const std::optional<std::string> json = history.Json("steady", start + std::chrono::milliseconds{1500});
    ASSERT_TRUE(json.has_value());
    const std::string snapshot = std::to_string(Running("steady", 1).snapshotNs / nanoseconds_per_millisecond);
    EXPECT_EQ(json.value(),
              "{\"name\":\"steady\",\"samples\":["
              "{\"ageMs\":1500,\"snapshotMs\":" + snapshot + ",\"state\":\"Running\",\"cpuPercent\":null,"
              "\"memoryBytes\":1048576,\"gpuPercent\":null,\"vramBytes\":null},"
              "{\"ageMs\":1000,\"snapshotMs\":" + snapshot + ",\"state\":\"Running\",\"cpuPercent\":null,"
              "\"memoryBytes\":2097152,\"gpuPercent\":null,\"vramBytes\":null}]}");
}

TEST(ServiceHistoryTest, JsonReadsBackWithANameThatNeedsEscaping)
{
    status_table::StatusTable table{};
    ServiceHistory history{};
    const std::string name = "quo\"te\\d";
    Take(table, history, {Running(name, 1)}, start);
    Take(table, history, {Running(name, 2)}, start + report_period);
    const std::optional<std::string> json = history.Json(name, start + report_period);
    ASSERT_TRUE(json.has_value());

    config_section::ConfigValue document{};
    std::string error{};
    ASSERT_EQ(config_section::ParseConfigText(json.value(), document, error), config_section::LoadCode::Ok) << error;
    const config_section::ConfigValue* readName = config_section::FindValue(document, "name");
    ASSERT_NE(readName, nullptr);
    EXPECT_EQ(readName->text, name);
    const config_section::ConfigValue* samples = config_section::FindValue(document, "samples");
    ASSERT_NE(samples, nullptr);
    ASSERT_EQ(samples->children.size(), 2U);
    const config_section::ConfigValue* memory = config_section::FindValue(samples->children[1], "memoryBytes");
    ASSERT_NE(memory, nullptr);
    EXPECT_EQ(memory->text, "2097152");
}

TEST(ServiceHistoryTest, JsonOfAServiceNotReportedIsNullopt)
{
    status_table::StatusTable table{};
    ServiceHistory history{};
    EXPECT_FALSE(history.Json("steady", start).has_value());
    Take(table, history, {Running("steady", 1)}, start);
    EXPECT_FALSE(history.Json("nosuch", start).has_value());
}

TEST(ServiceHistoryTest, AllJsonHoldsEveryServiceInTheOrderOfTheirNames)
{
    status_table::StatusTable table{};
    ServiceHistory history{};
    Take(table, history, {Running("steady", 1), Running("alpha", 4)}, start);
    Take(table, history, {Running("steady", 2), Running("alpha", 5)}, start + report_period);

    const std::string json = history.AllJson(start + report_period);
    EXPECT_TRUE(json.starts_with("{\"services\":[{\"name\":\"alpha\",\"samples\":[{\"ageMs\":500,")) << json;
    EXPECT_TRUE(Holds(json, "]},{\"name\":\"steady\",\"samples\":[{\"ageMs\":500,")) << json;
    EXPECT_EQ(Count(json, sample_key), 4U) << json;
    EXPECT_TRUE(Holds(json, "\"memoryBytes\":5242880")) << json;
}

TEST(ServiceHistoryTest, AllJsonBeforeTheFirstReportHasNoService)
{
    const ServiceHistory history{};
    EXPECT_EQ(history.AllJson(start), "{\"services\":[]}");
}

TEST(ServiceHistoryTest, AllJsonLeavesOutSamplesOlderThanTheSpan)
{
    status_table::StatusTable table{};
    ServiceHistory history{web_gateway::max_history_samples, short_span};
    Take(table, history, {Running("steady", 1)}, start);
    Take(table, history, {Running("steady", 2)}, start + short_span);

    const std::string json = history.AllJson(start + short_span + report_period);
    EXPECT_EQ(Count(json, sample_key), 1U) << json;
    EXPECT_TRUE(Holds(json, "\"memoryBytes\":2097152")) << json;
}

TEST(ServiceAreaTest, UsageHoldsEveryService)
{
    const FakeManager manager{{Record("steady", tepegoz::RuntimeState::Running, 100),
                               Record("idle", tepegoz::RuntimeState::Stopped, 0)}};
    web_gateway::WebGateway gateway{SettingsFor(manager.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(ServicesOnceReported(gateway.Port()));

    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result result = client.Get("/api/usage");
    ASSERT_TRUE(result);
    ASSERT_EQ(result->status, ok);
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");
    EXPECT_TRUE(result->body.starts_with("{\"services\":[{\"name\":\"idle\",\"samples\":[")) << result->body;
    EXPECT_TRUE(Holds(result->body, "{\"name\":\"steady\",\"samples\":[{\"ageMs\":")) << result->body;
    EXPECT_TRUE(Holds(result->body, "\"memoryBytes\":67108864")) << result->body;
}

TEST(ServiceAreaTest, UsageBeforeTheFirstReportHasNoService)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result result = client.Get("/api/usage");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, ok);
    EXPECT_EQ(result->body, "{\"services\":[]}");
}

TEST(ServiceAreaTest, HistoryHoldsTheReportsOfEachService)
{
    const FakeManager manager{{Record("steady", tepegoz::RuntimeState::Running, 100),
                               Record("idle", tepegoz::RuntimeState::Stopped, 0)}};
    web_gateway::WebGateway gateway{SettingsFor(manager.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);

    const httplib::Result steady = HistoryWithSamples(gateway.Port(), "steady", 3);
    ASSERT_TRUE(steady);
    ASSERT_EQ(steady->status, ok);
    EXPECT_EQ(steady->get_header_value("Content-Type"), "application/json");
    EXPECT_TRUE(steady->body.starts_with("{\"name\":\"steady\",\"samples\":[{\"ageMs\":")) << steady->body;
    EXPECT_TRUE(Holds(steady->body, "\"state\":\"Running\"")) << steady->body;
    EXPECT_TRUE(Holds(steady->body, "\"memoryBytes\":67108864")) << steady->body;

    const httplib::Result idle = HistoryWithSamples(gateway.Port(), "idle", 1);
    ASSERT_TRUE(idle);
    ASSERT_EQ(idle->status, ok);
    EXPECT_TRUE(Holds(idle->body, "\"state\":\"Stopped\"")) << idle->body;
    EXPECT_TRUE(Holds(idle->body, "\"memoryBytes\":null")) << idle->body;
    EXPECT_FALSE(Holds(idle->body, "\"state\":\"Running\"")) << idle->body;
}

TEST(ServiceAreaTest, HistoryOfAServiceNotReportedIsNotFound)
{
    const FakeManager manager{{Record("steady", tepegoz::RuntimeState::Running, 100)}};
    web_gateway::WebGateway gateway{SettingsFor(manager.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(ServicesOnceReported(gateway.Port()));

    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result result = client.Get("/api/history?name=nosuch");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, not_found);
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");
    EXPECT_TRUE(Holds(result->body, "\"error\":")) << result->body;
}

TEST(ServiceAreaTest, HistoryBeforeTheFirstReportIsNotFound)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result result = client.Get("/api/history?name=steady");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, not_found);
}

TEST(ServiceAreaTest, HistoryWithoutANameIsABadRequest)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};
    for (const std::string& path : {"/api/history", "/api/history?name="})
    {
        const httplib::Result result = client.Get(path);
        ASSERT_TRUE(result) << path;
        EXPECT_EQ(result->status, bad_request) << path;
        EXPECT_TRUE(Holds(result->body, "\"error\":")) << path << ": " << result->body;
    }
}

TEST(ServiceAreaTest, ServesTheServiceViewWithThePage)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};

    const httplib::Result page = client.Get("/");
    ASSERT_TRUE(page);
    EXPECT_TRUE(Holds(page->body, "<script src=\"service.js\"></script>")) << page->body;
    EXPECT_TRUE(Holds(page->body, "<link rel=\"stylesheet\" href=\"service.css\">")) << page->body;

    const httplib::Result script = client.Get("/service.js");
    ASSERT_TRUE(script);
    EXPECT_EQ(script->status, ok);
    EXPECT_EQ(script->get_header_value("Content-Type"), "text/javascript; charset=utf-8");
    EXPECT_TRUE(Holds(script->body, "'api/history?name='")) << script->body;

    const httplib::Result style = client.Get("/service.css");
    ASSERT_TRUE(style);
    EXPECT_EQ(style->status, ok);
    EXPECT_EQ(style->get_header_value("Content-Type"), "text/css; charset=utf-8");

    // Each service's name in the table leads to its view.
    const httplib::Result services = client.Get("/services.js");
    ASSERT_TRUE(services);
    EXPECT_TRUE(Holds(services->body, "'#service/' + encodeURIComponent(name)")) << services->body;
}

TEST(ServiceAreaTest, ServesTheUsageViewAndTheSharedChartsWithThePage)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};

    // charts.js draws for both views, so it comes before them.
    const httplib::Result page = client.Get("/");
    ASSERT_TRUE(page);
    EXPECT_TRUE(Holds(page->body, "<script src=\"app.js\"></script>\n<script src=\"charts.js\"></script>"))
        << page->body;
    EXPECT_TRUE(Holds(page->body, "<script src=\"usage.js\"></script>")) << page->body;
    EXPECT_TRUE(Holds(page->body, "<link rel=\"stylesheet\" href=\"usage.css\">")) << page->body;

    const httplib::Result usage = client.Get("/usage.js");
    ASSERT_TRUE(usage);
    EXPECT_EQ(usage->status, ok);
    EXPECT_TRUE(Holds(usage->body, "fetch('api/usage'")) << usage->body;

    const httplib::Result charts = client.Get("/charts.js");
    ASSERT_TRUE(charts);
    EXPECT_EQ(charts->status, ok);
    EXPECT_TRUE(Holds(charts->body, "window.Goz.charts = charts;")) << charts->body;

    // The Service view's Pop out opens the Usage view in a tab of its own.
    const httplib::Result service = client.Get("/service.js");
    ASSERT_TRUE(service);
    EXPECT_TRUE(Holds(service->body, "href=\"#usage\" target=\"_blank\"")) << service->body;
}
