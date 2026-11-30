#include "ServiceHistory.hpp"
#include "ServiceRegistry.hpp"
#include "StatusTable.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace web_gateway
{

namespace
{

using Clock = std::chrono::steady_clock;

constexpr std::int64_t nanoseconds_per_millisecond = 1000000;
constexpr std::string_view null_json = "null";

std::string OneDecimal(double value)
{
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "%.1f", value);
    return std::string{buffer};
}

std::string NumberOrNull(const std::optional<std::uint64_t>& value)
{
    return value.has_value() ? std::to_string(value.value()) : std::string{null_json};
}

std::string NumberOrNull(const std::optional<int>& value)
{
    return value.has_value() ? std::to_string(value.value()) : std::string{null_json};
}

// By the rules the report's JSON follows (ServiceJson in WebGateway.cpp), so a graph and a tile agree.
HistorySample SampleOf(const status_table::StatusTable& table, const status_table::ServiceSample& sample,
                       Clock::time_point now)
{
    const bool alive = status_table::IsAlive(sample.state) && sample.pid > 0;
    const bool sampled = alive && sample.gpuState == status_table::GpuState::Sampled;

    HistorySample out{};
    out.takenAt = now;
    out.snapshotMs = sample.snapshotNs / nanoseconds_per_millisecond;
    out.state = sample.state;
    if (alive)
    {
        out.cpuPercent = table.CpuPercent(sample.name);
        out.memoryBytes = sample.memoryBytes;
    }

    if (sampled)
    {
        out.vramBytes = sample.vramBytes;
        if (sample.gpuPercent >= 0)
        {
            out.gpuPercent = sample.gpuPercent;
        }
    }
    return out;
}

std::string SampleJson(const HistorySample& sample, Clock::time_point now)
{
    const long long age = std::chrono::duration_cast<std::chrono::milliseconds>(now - sample.takenAt).count();

    service_registry::JsonObject object{};
    object.AddNumber("ageMs", std::max(age, 0LL));
    object.AddNumber("snapshotMs", sample.snapshotMs);
    object.AddText("state", status_table::StateName(sample.state));
    object.AddJson("cpuPercent",
                   sample.cpuPercent.has_value() ? OneDecimal(sample.cpuPercent.value()) : std::string{null_json});
    object.AddJson("memoryBytes", NumberOrNull(sample.memoryBytes));
    object.AddJson("gpuPercent", NumberOrNull(sample.gpuPercent));
    object.AddJson("vramBytes", NumberOrNull(sample.vramBytes));
    return object.Text();
}

std::string SeriesJson(std::string_view name, const std::vector<HistorySample>& samples, Clock::time_point now)
{
    std::string list{"["};
    for (const HistorySample& sample : samples)
    {
        list += (list.size() > 1 ? "," : "") + SampleJson(sample, now);
    }
    list += "]";

    service_registry::JsonObject object{};
    object.AddText("name", name);
    object.AddJson("samples", list);
    return object.Text();
}

} // namespace

ServiceHistory::ServiceHistory(std::size_t maxSamples, std::chrono::milliseconds span)
    : maxSamples{maxSamples}
    , span{span}
{
}

void ServiceHistory::Add(const status_table::StatusTable& table, Clock::time_point now)
{
    const std::vector<status_table::ServiceSample>& report = table.Report();
    const std::lock_guard<std::mutex> lock{mutex};
    std::erase_if(services, [&report](const SeriesMap::value_type& entry)
        {
            return std::none_of(report.begin(), report.end(), [&entry](const status_table::ServiceSample& sample)
                {
                    return sample.name == entry.first;
                });
        });

    for (const status_table::ServiceSample& sample : report)
    {
        std::deque<HistorySample>& series = services[sample.name];
        series.push_back(SampleOf(table, sample, now));
        while (!series.empty() && (series.size() > maxSamples || now - series.front().takenAt > span))
        {
            series.pop_front();
        }
    }
}

std::vector<HistorySample> ServiceHistory::Samples(std::string_view name, Clock::time_point now) const
{
    std::vector<HistorySample> out{};
    (void)CopyRecent(name, now, out);
    return out;
}

std::optional<std::string> ServiceHistory::Json(std::string_view name, Clock::time_point now) const
{
    std::vector<HistorySample> recent{};
    if (!CopyRecent(name, now, recent))
    {
        return std::nullopt;
    }

    // Written outside the lock: a full history is some 200 KB of JSON.
    return SeriesJson(name, recent, now);
}

std::string ServiceHistory::AllJson(Clock::time_point now) const
{
    std::vector<std::pair<std::string, std::vector<HistorySample>>> all{};
    {
        const std::lock_guard<std::mutex> lock{mutex};
        for (const SeriesMap::value_type& entry : services)
        {
            std::vector<HistorySample>& recent = all.emplace_back(entry.first, std::vector<HistorySample>{}).second;
            std::copy_if(entry.second.begin(), entry.second.end(), std::back_inserter(recent),
                         [this, now](const HistorySample& sample) { return now - sample.takenAt <= span; });
        }
    }

    // Written outside the lock, as Json is: some 200 KB for each service.
    std::string list{"["};
    for (const std::pair<std::string, std::vector<HistorySample>>& entry : all)
    {
        list += (list.size() > 1 ? "," : "") + SeriesJson(entry.first, entry.second, now);
    }
    list += "]";

    service_registry::JsonObject object{};
    object.AddJson("services", list);
    return object.Text();
}

bool ServiceHistory::CopyRecent(std::string_view name, Clock::time_point now, std::vector<HistorySample>& out) const
{
    const std::lock_guard<std::mutex> lock{mutex};
    const SeriesMap::const_iterator found = services.find(name);
    if (found == services.end())
    {
        return false;
    }

    std::copy_if(found->second.begin(), found->second.end(), std::back_inserter(out),
                 [this, now](const HistorySample& sample) { return now - sample.takenAt <= span; });
    return true;
}

} // namespace web_gateway
