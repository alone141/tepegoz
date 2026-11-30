#pragma once

#include "EventStream.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace status_table
{
class StatusTable;
} // namespace status_table

namespace web_gateway
{

// Called on the following thread with the table once it has taken a report, before the streams hear of it.
using ReportListener = std::function<void(const status_table::StatusTable&)>;

// Follows the manager's health reports on a thread of its own and keeps the newest as the page's JSON. As a part
// of the event stream it sends each new report, and how long the manager has been quiet when none comes.
class ReportFeed : public StreamPart
{
public:
    /**
     * @brief Keep where the reports come from. Nothing is opened before Start.
     * @param endpoint The manager's report publisher.
     * @param machine The name of the manager's machine, for the JSON.
     * @param signal Bumped for each new report.
     */
    ReportFeed(std::string endpoint, std::string machine, ChangeSignal& signal);

    ~ReportFeed() override;

    ReportFeed(const ReportFeed&) = delete;
    ReportFeed& operator=(const ReportFeed&) = delete;

    /**
     * @brief Begin following the reports. Does nothing when already following.
     */
    void Start();

    /**
     * @brief Stop following and wait for the thread. What was read stays.
     */
    void Stop();

    /**
     * @brief Return the newest report as ServicesJson writes it.
     * @return The JSON, or std::nullopt before the first report.
     */
    std::optional<std::string> NewestJson() const;

    /**
     * @brief Tell whether the newest report has a service of this name.
     * @param name The service's ProcessName.
     * @return true when it has; false also before the first report.
     */
    bool HasService(std::string_view name) const;

    /**
     * @brief Append a "report" event when there is a report the stream has not had, or a "quiet" event with how
     *        long ago the last one came when @p quiet.
     * @param mark The number of the last report the stream had.
     * @param quiet Nothing changed for a while, or the stream has just opened.
     * @param out Receives the event.
     */
    void AppendNew(std::uint64_t& mark, bool quiet, std::string& out) const override;

    /**
     * @brief Have @p listener called with each report taken from now on. Call before Start.
     * @param listener Called on the following thread with the table that has just taken the report.
     */
    void Listen(ReportListener listener);

private:
    void Follow();
    void Take(std::string_view bytes);

    std::string endpoint;
    std::string machine;
    ChangeSignal& signal;
    std::atomic<bool> running{false};
    std::thread thread;
    // Only the following thread uses it: the CPU figures need the reports before.
    std::unique_ptr<status_table::StatusTable> table;
    mutable std::mutex mutex;
    // Under the mutex: the newest report, how many have come, when the newest did, and its services' names.
    std::string latest;
    std::uint64_t sequence = 0;
    std::chrono::steady_clock::time_point latestAt{};
    std::vector<std::string> names;
    // Set before Start, then only read by the following thread.
    std::vector<ReportListener> listeners;
};

} // namespace web_gateway
