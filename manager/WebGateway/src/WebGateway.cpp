#include "WebGateway.hpp"
#include "PageFiles.hpp"
#include "ServiceRegistry.hpp"
#include "StatusClient.hpp"
#include "StatusTable.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <httplib.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <zmq.hpp>

namespace web_gateway
{

namespace
{

using Clock = std::chrono::steady_clock;

constexpr std::chrono::milliseconds poll_step{200};
// Threads that are always there, and those kept free for ordinary requests when every stream is open.
constexpr std::size_t base_threads = 4;
constexpr std::size_t request_threads = 8;
// The trial takes no request with a body.
constexpr std::size_t max_request_bytes = 64 * 1024;
constexpr int http_port = 80;
constexpr int forbidden = 403;
constexpr int service_unavailable = 503;
constexpr std::string_view null_json = "null";
constexpr std::string_view json_type = "application/json";
constexpr std::string_view text_type = "text/plain; charset=utf-8";
constexpr std::string_view event_stream_type = "text/event-stream";
// How long a browser waits before it opens a lost stream again, in ms.
constexpr std::string_view stream_retry = "retry: 2000\n";

// What one open stream has been sent.
struct StreamState
{
    std::uint64_t seen = 0;
    bool begun = false;
};

std::string_view ContentType(std::string_view name)
{
    if (name.ends_with(".html"))
    {
        return "text/html; charset=utf-8";
    }

    if (name.ends_with(".css"))
    {
        return "text/css; charset=utf-8";
    }

    if (name.ends_with(".js"))
    {
        return "text/javascript; charset=utf-8";
    }

    return "application/octet-stream";
}

std::string HostName()
{
    char name[256]{};
    if (::gethostname(name, sizeof(name) - 1) != 0)
    {
        return "localhost";
    }

    return std::string{name};
}

std::string OneDecimal(double value)
{
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "%.1f", value);
    return std::string{buffer};
}

bool EqualsWithoutCase(std::string_view left, std::string_view right)
{
    return std::equal(left.begin(), left.end(), right.begin(), right.end(), [](unsigned char a, unsigned char b)
        {
            return std::tolower(a) == std::tolower(b);
        });
}

// The rule of the status table's HEARTBEAT column; std::nullopt where the table shows no value.
std::optional<std::string> HeartbeatText(const status_table::ServiceSample& sample, bool alive)
{
    if (!alive)
    {
        return std::nullopt;
    }

    if (sample.missedBeats > 0)
    {
        return std::to_string(sample.missedBeats) + " missed";
    }

    const std::chrono::nanoseconds sinceStart{sample.lastSeenNs - sample.startNs};
    if (sample.lastSeenNs <= 0 || sinceStart < status_table::heartbeat_after_start)
    {
        return std::nullopt;
    }

    const std::chrono::nanoseconds age{sample.snapshotNs - sample.lastSeenNs};
    return status_table::FormatDuration(age) + " ago";
}

std::string TextOrNull(const std::optional<std::string>& text)
{
    return text.has_value() ? service_registry::JsonString(text.value()) : std::string{null_json};
}

// One service, with the values of the status table's row: null where the table shows no value.
std::string ServiceJson(const status_table::ServiceSample& sample, std::optional<double> cpuPercent)
{
    const bool alive = status_table::IsAlive(sample.state) && sample.pid > 0;
    const bool sampled = alive && sample.gpuState == status_table::GpuState::Sampled;
    const std::chrono::nanoseconds uptime{sample.snapshotNs - sample.startNs};

    std::optional<std::string> uptimeText{};
    if (alive && sample.startNs > 0)
    {
        uptimeText = status_table::FormatDuration(uptime);
    }

    std::optional<std::string> memoryText{};
    if (alive)
    {
        memoryText = status_table::FormatBytes(sample.memoryBytes);
    }

    std::optional<std::string> vramText{};
    if (sampled)
    {
        vramText = status_table::FormatBytes(sample.vramBytes);
    }

    service_registry::JsonObject object{};
    object.AddText("name", sample.name);
    object.AddText("state", status_table::StateName(sample.state));
    object.AddFlag("alive", alive);
    object.AddJson("pid", alive ? std::to_string(sample.pid) : std::string{null_json});
    object.AddJson("uptime", TextOrNull(uptimeText));
    object.AddJson("cpuPercent",
                   alive && cpuPercent.has_value() ? OneDecimal(cpuPercent.value()) : std::string{null_json});
    object.AddJson("memory", TextOrNull(memoryText));
    object.AddJson("gpuPercent",
                   sampled && sample.gpuPercent >= 0 ? std::to_string(sample.gpuPercent) : std::string{null_json});
    object.AddJson("vram", TextOrNull(vramText));
    object.AddJson("heartbeat", TextOrNull(HeartbeatText(sample, alive)));
    object.AddNumber("missedBeats", sample.missedBeats);
    object.AddNumber("restarts", sample.restarts);
    object.AddFlag("restartToApply", sample.restartToApply);
    return object.Text();
}

std::string QuietEvent(std::optional<std::chrono::milliseconds> since)
{
    service_registry::JsonObject object{};
    object.AddJson("sinceMs", since.has_value() ? std::to_string(since.value().count()) : std::string{null_json});
    return "event: quiet\ndata: " + object.Text() + "\n\n";
}

} // namespace

std::string ServicesJson(const status_table::StatusTable& table, std::string_view machine)
{
    std::string services{"["};
    for (const status_table::ServiceSample& sample : table.Report())
    {
        services += (services.size() > 1 ? "," : "") + ServiceJson(sample, table.CpuPercent(sample.name));
    }
    services += "]";

    service_registry::JsonObject object{};
    object.AddText("machine", machine);
    object.AddJson("services", services);
    return object.Text();
}

bool IsOwnHost(std::string_view host, std::string_view listenAddress, int port)
{
    const std::string suffix = ":" + std::to_string(port);
    std::string_view name = host;
    if (name.ends_with(suffix))
    {
        name.remove_suffix(suffix.size());
    }
    else if (port != http_port)
    {
        return false;
    }

    if (name.empty())
    {
        return false;
    }

    const std::string bracketed = "[" + std::string{listenAddress} + "]";
    return EqualsWithoutCase(name, "localhost") || name == "127.0.0.1" || name == "[::1]" || name == listenAddress ||
           name == bracketed;
}

class WebGateway::Engine
{
public:
    explicit Engine(Settings settings)
        : settings{std::move(settings)}
        , machine{HostName()}
    {
        // The library's own options set SO_REUSEPORT, with which a second gateway could open the same port and
        // each would get some of the connections. SO_REUSEADDR alone lets a restarted gateway have its port back.
        server.set_socket_options([](socket_t socket)
            {
                httplib::set_socket_opt(socket, SOL_SOCKET, SO_REUSEADDR, 1);
            });
        // The server takes the queue as a plain pointer and deletes it itself.
        server.new_task_queue = []
            {
                return new httplib::ThreadPool{base_threads, static_cast<std::size_t>(max_streams) + request_threads};
            };
        server.set_payload_max_length(max_request_bytes);
        server.set_default_headers({
            {"Cache-Control", "no-store"},
            {"Content-Security-Policy", "default-src 'self'; frame-ancestors 'none'"},
            {"Referrer-Policy", "no-referrer"},
            {"X-Content-Type-Options", "nosniff"},
            {"X-Frame-Options", "DENY"},
        });
        AddRoutes();
    }

    ~Engine()
    {
        Stop();
    }

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // The server cannot listen a second time, so a gateway serves once: after Stop it stays stopped.
    StartCode Start()
    {
        if (started)
        {
            return StartCode::AlreadyStarted;
        }

        int bound = settings.port;
        if (settings.port == any_free_port)
        {
            bound = server.bind_to_any_port(settings.listenAddress);
        }
        else if (!server.bind_to_port(settings.listenAddress, settings.port))
        {
            bound = -1;
        }

        if (bound < 0)
        {
            return StartCode::BindFailed;
        }

        port = bound;
        started = true;
        running = true;
        reportThread = std::thread{[this] { FollowReports(); }};
        serverThread = std::thread{[this] { server.listen_after_bind(); }};
        server.wait_until_ready();
        return StartCode::Ok;
    }

    void Stop()
    {
        if (!running.exchange(false))
        {
            return;
        }

        {
            // Taken so that no stream is between its check of running and its wait.
            const std::lock_guard<std::mutex> lock{mutex};
        }
        changed.notify_all();
        server.stop();
        serverThread.join();
        reportThread.join();
        port = 0;
    }

    int Port() const
    {
        return port;
    }

private:
    void AddRoutes()
    {
        server.set_pre_routing_handler([this](const httplib::Request& request, httplib::Response& response)
            {
                if (IsOwnHost(request.get_header_value("Host"), settings.listenAddress, port))
                {
                    return httplib::Server::HandlerResponse::Unhandled;
                }

                response.status = forbidden;
                response.set_content("This name is not served here.\n", std::string{text_type});
                return httplib::Server::HandlerResponse::Handled;
            });

        for (const PageFile& file : PageFiles())
        {
            const std::string path = file.name == "index.html" ? std::string{"/"} : "/" + std::string{file.name};
            server.Get(path, [file](const httplib::Request&, httplib::Response& response)
                {
                    response.set_content(file.content.data(), file.content.size(), std::string{ContentType(file.name)});
                });
        }

        server.Get("/api/services", [this](const httplib::Request&, httplib::Response& response)
            {
                const std::lock_guard<std::mutex> lock{mutex};
                if (sequence == 0)
                {
                    response.status = service_unavailable;
                    response.set_content("{\"error\":\"No report from the manager yet\"}", std::string{json_type});
                    return;
                }

                response.set_content(latest, std::string{json_type});
            });

        server.Get("/api/events", [this](const httplib::Request&, httplib::Response& response)
            {
                if (streams.fetch_add(1) >= max_streams)
                {
                    streams.fetch_sub(1);
                    response.status = service_unavailable;
                    response.set_content("Too many open streams.\n", std::string{text_type});
                    return;
                }

                const std::shared_ptr<StreamState> state = std::make_shared<StreamState>();
                response.set_chunked_content_provider(
                    std::string{event_stream_type},
                    [this, state](std::size_t, httplib::DataSink& sink) { return WriteNextEvent(*state, sink); },
                    [this](bool) { streams.fetch_sub(1); });
            });
    }

    // Sends the newest report once it is newer than what the stream has, or how long the manager has been quiet.
    // False ends the stream: the gateway stops, or the browser has gone.
    bool WriteNextEvent(StreamState& state, httplib::DataSink& sink)
    {
        std::string event{};
        {
            std::unique_lock<std::mutex> lock{mutex};
            if (state.begun)
            {
                changed.wait_for(lock, quiet_period, [this, &state] { return !running || sequence != state.seen; });
            }

            if (!running)
            {
                return false;
            }

            if (!state.begun)
            {
                event.append(stream_retry);
            }

            if (sequence != state.seen)
            {
                event += "event: report\ndata: " + latest + "\n\n";
            }
            else if (sequence == 0)
            {
                event += QuietEvent(std::nullopt);
            }
            else
            {
                event += QuietEvent(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - latestAt));
            }

            state.seen = sequence;
            state.begun = true;
        }
        return sink.write(event.data(), event.size());
    }

    void TakeReport(std::string_view bytes, status_table::StatusTable& table)
    {
        std::vector<status_table::ServiceSample> report{};
        if (status_client::ParseReport(bytes, report) != status_client::ParseCode::Ok)
        {
            return;
        }

        table.Update(report);
        std::string json = ServicesJson(table, machine);
        {
            const std::lock_guard<std::mutex> lock{mutex};
            latest = std::move(json);
            latestAt = Clock::now();
            ++sequence;
        }
        changed.notify_all();
    }

    // cppzmq throws; an error here ends the following of reports and leaves the page saying that none come.
    void FollowReports()
    {
        try
        {
            zmq::socket_t socket{context, zmq::socket_type::sub};
            // Only the newest report counts: each holds every service.
            socket.set(zmq::sockopt::conflate, 1);
            socket.set(zmq::sockopt::linger, 0);
            socket.set(zmq::sockopt::subscribe, "");
            socket.connect(settings.reports);

            status_table::StatusTable table{};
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

                TakeReport(std::string_view{static_cast<const char*>(message.data()), message.size()}, table);
            }
        }
        catch (const zmq::error_t& error)
        {
            std::cerr << "Following the manager's reports at " << settings.reports << " ended: " << error.what()
                      << std::endl;
        }
    }

    Settings settings;
    std::string machine;
    httplib::Server server;
    zmq::context_t context;
    std::thread reportThread;
    std::thread serverThread;
    bool started = false;
    std::atomic<bool> running{false};
    std::atomic<int> port{0};
    std::atomic<int> streams{0};
    std::mutex mutex;
    std::condition_variable changed;
    // Under the mutex: the newest report as JSON, how many have come, and when the newest did.
    std::string latest;
    std::uint64_t sequence = 0;
    Clock::time_point latestAt{};
};

WebGateway::WebGateway(Settings settings)
    : engine{std::make_unique<Engine>(std::move(settings))}
{
}

WebGateway::~WebGateway() = default;

WebGateway::WebGateway(WebGateway&&) noexcept = default;

WebGateway& WebGateway::operator=(WebGateway&&) noexcept = default;

StartCode WebGateway::Start()
{
    return engine->Start();
}

void WebGateway::Stop()
{
    engine->Stop();
}

int WebGateway::Port() const
{
    return engine->Port();
}

StartCode ServeUntilSignalled(const Settings& settings)
{
    // Taken by sigwait instead of a handler, as the manager does. Blocked before the gateway's threads exist, so
    // each of them inherits it.
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
    sigset_t stopSignals;
    sigemptyset(&stopSignals);
    sigaddset(&stopSignals, SIGINT);
    sigaddset(&stopSignals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &stopSignals, nullptr);

    WebGateway gateway{settings};
    const StartCode code = gateway.Start();
    if (code != StartCode::Ok)
    {
        return code;
    }

    std::cout << "The page is at http://" << settings.listenAddress << ":" << gateway.Port() << "/ and shows the "
              << "reports from " << settings.reports << ". Ctrl+C stops it." << std::endl;
    int signum = 0;
    sigwait(&stopSignals, &signum);
    gateway.Stop();
    return StartCode::Ok;
}

} // namespace web_gateway
