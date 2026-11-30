#include "ReportFeed.hpp"
#include "ServiceRegistry.hpp"
#include "StatusClient.hpp"
#include "StatusTable.hpp"
#include "WebGateway.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <zmq.hpp>

namespace web_gateway
{

namespace
{

using Clock = std::chrono::steady_clock;

constexpr std::chrono::milliseconds poll_step{200};

std::string QuietEvent(std::optional<std::chrono::milliseconds> since)
{
    service_registry::JsonObject object{};
    object.AddJson("sinceMs", since.has_value() ? std::to_string(since.value().count()) : std::string{"null"});
    return "event: quiet\ndata: " + object.Text() + "\n\n";
}

} // namespace

ReportFeed::ReportFeed(std::string endpoint, std::string machine, ChangeSignal& signal)
    : endpoint{std::move(endpoint)}
    , machine{std::move(machine)}
    , signal{signal}
    , table{std::make_unique<status_table::StatusTable>()}
{
}

ReportFeed::~ReportFeed()
{
    Stop();
}

void ReportFeed::Start()
{
    if (running.exchange(true))
    {
        return;
    }

    thread = std::thread{[this] { Follow(); }};
}

void ReportFeed::Stop()
{
    running = false;
    if (thread.joinable())
    {
        thread.join();
    }
}

std::optional<std::string> ReportFeed::NewestJson() const
{
    const std::lock_guard<std::mutex> lock{mutex};
    if (sequence == 0)
    {
        return std::nullopt;
    }

    return latest;
}

bool ReportFeed::HasService(std::string_view name) const
{
    const std::lock_guard<std::mutex> lock{mutex};
    return std::find(names.begin(), names.end(), name) != names.end();
}

void ReportFeed::AppendNew(std::uint64_t& mark, bool quiet, std::string& out) const
{
    const std::lock_guard<std::mutex> lock{mutex};
    if (sequence != mark)
    {
        out += "event: report\ndata: " + latest + "\n\n";
        mark = sequence;
        return;
    }

    if (!quiet)
    {
        return;
    }

    if (sequence == 0)
    {
        out += QuietEvent(std::nullopt);
        return;
    }

    out += QuietEvent(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - latestAt));
}

void ReportFeed::Listen(ReportListener listener)
{
    listeners.push_back(std::move(listener));
}

void ReportFeed::Take(std::string_view bytes)
{
    std::vector<status_table::ServiceSample> report{};
    if (status_client::ParseReport(bytes, report) != status_client::ParseCode::Ok)
    {
        return;
    }

    table->Update(report);
    for (const ReportListener& listener : listeners)
    {
        listener(*table);
    }

    std::string json = ServicesJson(*table, machine);
    std::vector<std::string> reported{};
    for (const status_table::ServiceSample& sample : report)
    {
        reported.push_back(sample.name);
    }

    {
        const std::lock_guard<std::mutex> lock{mutex};
        latest = std::move(json);
        names = std::move(reported);
        latestAt = Clock::now();
        ++sequence;
    }
    signal.Bump();
}

// cppzmq throws; an error here ends the following of reports and leaves the page saying that none come.
void ReportFeed::Follow()
{
    try
    {
        zmq::context_t context{};
        zmq::socket_t socket{context, zmq::socket_type::sub};
        // Only the newest report counts: each holds every service.
        socket.set(zmq::sockopt::conflate, 1);
        socket.set(zmq::sockopt::linger, 0);
        socket.set(zmq::sockopt::subscribe, "");
        socket.connect(endpoint);

        while (running)
        {
            zmq::pollitem_t items[] = {{socket.handle(), 0, ZMQ_POLLIN, 0}};
            zmq::poll(items, 1, poll_step);
            if ((items[0].revents & ZMQ_POLLIN) == 0)
            {
                continue;
            }

            zmq::message_t message{};
            if (!socket.recv(message, zmq::recv_flags::dontwait))
            {
                continue;
            }

            Take(std::string_view{static_cast<const char*>(message.data()), message.size()});
        }
    }
    catch (const zmq::error_t& error)
    {
        std::cerr << "Following the manager's reports at " << endpoint << " ended: " << error.what() << std::endl;
    }
}

} // namespace web_gateway
