#pragma once

// What the gateway's test files share: stand-ins for the manager's report publisher and broker, and a client that
// asks the gateway as the page does. Each area of the page has a test file of its own, which uses these.

#include "RuntimeHealth.hpp"
#include "StatusTable.hpp"
#include "WebGateway.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <httplib.h>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <zmq.hpp>

namespace gateway_test
{

constexpr std::chrono::milliseconds report_period{50};
constexpr std::chrono::milliseconds ask_again_after{20};
constexpr std::chrono::milliseconds short_command_timeout{300};
constexpr std::chrono::seconds answer_timeout{5};
// Long enough for a stream to notice that its reader has gone: it writes at least once each quiet_period.
constexpr std::chrono::seconds stream_close_timeout{10};
constexpr std::int64_t nanoseconds_per_second = 1000000000;
constexpr std::uint64_t megabyte = 1024 * 1024;
constexpr int ok = 200;
constexpr int bad_request = 400;
constexpr int forbidden = 403;
constexpr int not_found = 404;
constexpr int service_unavailable = 503;
constexpr int gateway_timeout = 504;
constexpr const char* loopback = "127.0.0.1";
// Nothing listens on port 1, so a gateway sent there gets no report and reaches no broker.
constexpr const char* no_manager = "tcp://127.0.0.1:1";
// "Ayşe", as the page sends it, and as the gateway records it.
constexpr const char* encoded_user = "Ay%C5%9Fe";
constexpr const char* decoded_user = "Ay\xC5\x9F" "e";

/**
 * @brief Make a service of the status table that has run for 90 s.
 * @param name The service's name.
 * @param state Its state.
 * @param pid Its pid.
 * @return The sample.
 */
status_table::ServiceSample Sample(const std::string& name, status_table::ServiceState state, int pid);

/**
 * @brief Make a service's health report as the manager publishes it, started 90 s ago.
 * @param name The service's name.
 * @param state Its state.
 * @param pid Its pid.
 * @return The report.
 */
tepegoz::DetailedHealthReport Record(const std::string& name, tepegoz::RuntimeState state, int pid);

// A stand-in manager: publishes its services' reports every report_period, as the real one does.
class FakeManager
{
public:
    /**
     * @brief Bind a publisher on a free port of 127.0.0.1 and begin publishing.
     * @param services The reports to publish.
     */
    explicit FakeManager(std::vector<tepegoz::DetailedHealthReport> services);

    /**
     * @brief Stop publishing.
     */
    ~FakeManager();

    FakeManager(const FakeManager&) = delete;
    FakeManager& operator=(const FakeManager&) = delete;

    // Where the reports are published.
    std::string endpoint;

private:
    void Run();

    std::vector<tepegoz::DetailedHealthReport> services;
    zmq::context_t context;
    zmq::socket_t publisher;
    std::atomic<bool> running{true};
    std::thread thread;
};

enum class BrokerAnswer
{
    Accept,
    Refuse,
    Silent,
};

// A stand-in broker with the manager behind it: takes the commands a GUI sends and answers them as told.
class FakeBroker
{
public:
    /**
     * @brief Bind a ROUTER on a free port of 127.0.0.1 and begin taking commands.
     * @param answer How each command is answered.
     */
    explicit FakeBroker(BrokerAnswer answer);

    /**
     * @brief Stop taking commands.
     */
    ~FakeBroker();

    FakeBroker(const FakeBroker&) = delete;
    FakeBroker& operator=(const FakeBroker&) = delete;

    /**
     * @brief Return the commands taken so far.
     * @return Each as "<sender> <code> <service>", in order.
     */
    std::vector<std::string> Received() const;

    // Where the broker listens.
    std::string endpoint;

private:
    void Run();

    BrokerAnswer answer;
    zmq::context_t context;
    zmq::socket_t router;
    std::atomic<bool> running{true};
    std::thread thread;
    mutable std::mutex mutex;
    std::vector<std::string> received;
};

/**
 * @brief Make the settings of a gateway on a free port, with a short command timeout.
 * @param reports Where the reports come from.
 * @param commands Where the broker is.
 * @return The settings.
 */
web_gateway::Settings SettingsFor(const std::string& reports, const std::string& commands = no_manager);

/**
 * @brief Tell whether a text holds another.
 * @param text The text.
 * @param part What to look for.
 * @return true when @p text holds @p part.
 */
bool Holds(std::string_view text, std::string_view part);

/**
 * @brief Make the headers of a request that changes something, with the name of who sends it.
 * @param user The name, percent-encoded.
 * @return The headers.
 */
httplib::Headers WithUser(const std::string& user = encoded_user);

/**
 * @brief Ask for the services until the gateway has a report, or answer_timeout passes. Giving up is a test
 *        failure that tells what the gateway answered meanwhile.
 * @param port The gateway's port.
 * @return The last answer.
 */
httplib::Result ServicesOnceReported(int port);

/**
 * @brief Read the stream of events until it holds @p until, or answer_timeout passes.
 * @param port The gateway's port.
 * @param until The text to wait for.
 * @return What was read.
 */
std::string ReadStream(int port, std::string_view until);

/**
 * @brief Open a stream and close it at once.
 * @param port The gateway's port.
 * @return The status it was answered with, or 0 without an answer.
 */
int StreamStatus(int port);

// A gateway with a stand-in manager that reports "steady" running and "idle" stopped, and a stand-in broker.
class CommandFixture
{
public:
    /**
     * @brief Start the stand-ins. The gateway is made, not started.
     * @param answer How the broker answers commands.
     */
    explicit CommandFixture(BrokerAnswer answer);

    /**
     * @brief Start the gateway and wait for its first report.
     * @return true when it serves and has a report.
     */
    bool Started();

    /**
     * @brief Send a POST without a body to the gateway.
     * @param path The path.
     * @param headers The headers; by default the name of who sends it.
     * @return The answer.
     */
    httplib::Result Post(const std::string& path, const httplib::Headers& headers = WithUser());

    FakeManager manager;
    FakeBroker broker;
    web_gateway::WebGateway gateway;
};

} // namespace gateway_test
