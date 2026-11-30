#include "GatewayTestSupport.hpp"
#include "TepegozCommands.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <zmq.hpp>
#include <zmq_addon.hpp>

namespace gateway_test
{

namespace
{

using Clock = std::chrono::steady_clock;

constexpr std::chrono::milliseconds broker_poll{50};

} // namespace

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

FakeManager::FakeManager(std::vector<tepegoz::DetailedHealthReport> services)
    : services{std::move(services)}
    , publisher{context, zmq::socket_type::pub}
{
    publisher.set(zmq::sockopt::linger, 0);
    publisher.bind("tcp://127.0.0.1:*");
    endpoint = publisher.get(zmq::sockopt::last_endpoint);
    thread = std::thread{[this] { Run(); }};
}

FakeManager::~FakeManager()
{
    running = false;
    thread.join();
}

void FakeManager::Run()
{
    while (running)
    {
        std::string bytes(services.size() * sizeof(tepegoz::DetailedHealthReport), '\0');
        std::memcpy(bytes.data(), services.data(), bytes.size());
        (void)publisher.send(zmq::buffer(bytes), zmq::send_flags::none);
        std::this_thread::sleep_for(report_period);
    }
}

FakeBroker::FakeBroker(BrokerAnswer answer)
    : answer{answer}
    , router{context, zmq::socket_type::router}
{
    router.set(zmq::sockopt::linger, 0);
    // As the manager's broker: a new connection under an identity in use takes it over.
    router.set(zmq::sockopt::router_handover, 1);
    router.bind("tcp://127.0.0.1:*");
    endpoint = router.get(zmq::sockopt::last_endpoint);
    thread = std::thread{[this] { Run(); }};
}

FakeBroker::~FakeBroker()
{
    running = false;
    thread.join();
}

std::vector<std::string> FakeBroker::Received() const
{
    const std::lock_guard<std::mutex> lock{mutex};
    return received;
}

void FakeBroker::Run()
{
    while (running)
    {
        zmq::pollitem_t items[] = {{router.handle(), 0, ZMQ_POLLIN, 0}};
        zmq::poll(items, 1, broker_poll);
        if ((items[0].revents & ZMQ_POLLIN) == 0)
        {
            continue;
        }

        std::vector<zmq::message_t> frames{};
        if (!zmq::recv_multipart(router, std::back_inserter(frames), zmq::recv_flags::dontwait) ||
            frames.size() != 3 || frames[2].size() != sizeof(tepegoz::CommandMessage))
        {
            continue;
        }

        tepegoz::CommandMessage message{};
        std::memcpy(&message, frames[2].data(), sizeof(message));
        const std::string sender = frames[0].to_string();
        {
            const std::lock_guard<std::mutex> lock{mutex};
            received.push_back(sender + " " + std::to_string(static_cast<int>(message.command)) + " " +
                               std::string{message.serviceName});
        }

        if (answer == BrokerAnswer::Silent)
        {
            continue;
        }

        const std::string reply = answer == BrokerAnswer::Accept ? "1" : "0";
        (void)router.send(zmq::buffer(sender), zmq::send_flags::sndmore);
        (void)router.send(zmq::buffer(tepegoz::comm::tepegoz_id), zmq::send_flags::sndmore);
        (void)router.send(zmq::buffer(reply), zmq::send_flags::none);
    }
}

web_gateway::Settings SettingsFor(const std::string& reports, const std::string& commands)
{
    web_gateway::Settings settings{};
    settings.reports = reports;
    settings.commands = commands;
    settings.broker = no_manager;
    settings.port = web_gateway::any_free_port;
    settings.commandTimeout = short_command_timeout;
    return settings;
}

bool Holds(std::string_view text, std::string_view part)
{
    return text.find(part) != std::string_view::npos;
}

httplib::Headers WithUser(const std::string& user)
{
    return httplib::Headers{{std::string{web_gateway::user_header}, user}};
}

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

CommandFixture::CommandFixture(BrokerAnswer answer)
    : manager{{Record("steady", tepegoz::RuntimeState::Running, 100),
               Record("idle", tepegoz::RuntimeState::Stopped, 0)}}
    , broker{answer}
    , gateway{SettingsFor(manager.endpoint, broker.endpoint)}
{
}

bool CommandFixture::Started()
{
    return gateway.Start() == web_gateway::StartCode::Ok && static_cast<bool>(ServicesOnceReported(gateway.Port()));
}

httplib::Result CommandFixture::Post(const std::string& path, const httplib::Headers& headers)
{
    httplib::Client client{loopback, gateway.Port()};
    return client.Post(path, headers);
}

} // namespace gateway_test
