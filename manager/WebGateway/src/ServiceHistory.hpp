#pragma once

#include "StatusTable.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace web_gateway
{

// How far back a service's history reaches, as Göz keeps it.
constexpr std::chrono::milliseconds history_span{std::chrono::minutes{15}};
// The samples kept for one service: history_span of the manager's one report every 500 ms.
constexpr std::size_t max_history_samples = 1800;

// One service in one report, as its graphs and state band need it. A figure is std::nullopt where the report's JSON
// has null: without a live process, without a CPU figure yet, or without GPU data.
struct HistorySample
{
    // When the gateway took the report, on its steady clock. A sample's age is measured from it.
    std::chrono::steady_clock::time_point takenAt{};
    // The manager's time of the report, wall-clock ms since the epoch, as the report event gives it.
    std::int64_t snapshotMs = 0;
    status_table::ServiceState state = status_table::ServiceState::Unknown;
    std::optional<double> cpuPercent;
    std::optional<std::uint64_t> memoryBytes;
    std::optional<int> gpuPercent;
    std::optional<std::uint64_t> vramBytes;
};

// The recent figures and states of each service the reports have, for the graphs of a service's view. Bounded in
// time and in count, and a service that leaves the reports is forgotten. Safe to use from several threads at once.
class ServiceHistory
{
public:
    /**
     * @brief Keep the bounds. Nothing is kept before the first report.
     * @param maxSamples The samples kept for one service; beyond it the oldest go.
     * @param span How old a sample may become before it goes.
     */
    explicit ServiceHistory(std::size_t maxSamples = max_history_samples,
                            std::chrono::milliseconds span = history_span);

    ServiceHistory(const ServiceHistory&) = delete;
    ServiceHistory& operator=(const ServiceHistory&) = delete;

    /**
     * @brief Take the newest report: a sample of each of its services, after the ones before. A service it does not
     *        have is forgotten.
     * @param table The table that has just taken the report, for its services and their CPU figures.
     * @param now When the report came, on the steady clock. Each call gives a time no earlier than the last.
     */
    void Add(const status_table::StatusTable& table, std::chrono::steady_clock::time_point now);

    /**
     * @brief Return a service's samples that are no older than the span, oldest first.
     * @param name The service's ProcessName.
     * @param now The time their age is measured at, on the steady clock.
     * @return The samples; none for a service the newest report does not have.
     */
    std::vector<HistorySample> Samples(std::string_view name, std::chrono::steady_clock::time_point now) const;

    /**
     * @brief Write a service's samples as the page reads them: {"name", "samples"}, each sample with its age in ms
     *        and the figures under the names the report event gives them.
     * @param name The service's ProcessName.
     * @param now The time their age is measured at, on the steady clock.
     * @return The JSON, oldest sample first, or std::nullopt when the newest report has no service of this name.
     */
    std::optional<std::string> Json(std::string_view name, std::chrono::steady_clock::time_point now) const;

    /**
     * @brief Write every service's samples, for the view that compares them: {"services": [...]}, each service as
     *        Json writes it, in the order of their names.
     * @param now The time their age is measured at, on the steady clock.
     * @return The JSON; its list is empty before the first report.
     */
    std::string AllJson(std::chrono::steady_clock::time_point now) const;

private:
    using SeriesMap = std::map<std::string, std::deque<HistorySample>, std::less<>>;

    bool CopyRecent(std::string_view name, std::chrono::steady_clock::time_point now,
                    std::vector<HistorySample>& out) const;

    std::size_t maxSamples;
    std::chrono::milliseconds span;
    mutable std::mutex mutex;
    SeriesMap services;
};

} // namespace web_gateway
