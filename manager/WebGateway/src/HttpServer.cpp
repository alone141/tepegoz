#include "HttpServer.hpp"
#include "WebGateway.hpp"

#include <atomic>
#include <cstddef>
#include <exception>
#include <httplib.h>
#include <map>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unordered_map>
#include <utility>

namespace web_gateway
{

namespace
{

constexpr std::size_t base_threads = 4;
// Threads kept free for ordinary requests while every stream is open.
constexpr std::size_t request_threads = 8;
// The page sends small JSON bodies; a service's definition is the largest.
constexpr std::size_t max_request_bytes = 64 * 1024;
constexpr int bad_request = 400;
constexpr int forbidden = 403;
constexpr int internal_error = 500;
constexpr int service_unavailable = 503;
constexpr std::string_view text_type = "text/plain; charset=utf-8";
constexpr std::string_view event_stream_type = "text/event-stream";
constexpr std::string_view origin_scheme = "http://";

void Refuse(httplib::Response& response, int status, std::string_view text)
{
    response.status = status;
    response.set_content(std::string{text} + "\n", std::string{text_type});
}

// Why a request under another name is refused, the names it may use, and how to add one.
std::string NotServedText(std::string_view host, const std::vector<std::string>& names)
{
    constexpr std::size_t shown_host_bytes = 100;
    std::string text = "This page does not answer to the name \"" + std::string{host.substr(0, shown_host_bytes)} +
                       "\". It answers only to this machine's own names, so that another web site cannot reach it "
                       "under a name of its own (DNS rebinding):\n";
    for (const std::string& name : names)
    {
        text += "  " + name + "\n";
    }
    text += "To reach it by another name, add the name to Hosts under Tepegoz: Web in the manager's configuration "
            "and restart the manager, or give tepegoz web --host NAME.";
    return text;
}

std::string_view UserProblem(UserCode code)
{
    switch (code)
    {
    case UserCode::Ok:
        return "";
    case UserCode::Missing:
        return "Give your name: a request that changes something needs it.";
    case UserCode::Malformed:
        return "The name cannot be read: it must be UTF-8 without control characters, percent-encoded.";
    case UserCode::TooLong:
        return "The name is too long.";
    }
    return "The name cannot be read.";
}

HttpRequest Converted(const httplib::Request& request, Method method)
{
    HttpRequest out{};
    out.method = method;
    out.path = request.path;
    out.body = request.body;
    out.remoteAddress = request.remote_addr;
    for (const std::pair<const std::string, std::string>& part : request.path_params)
    {
        out.pathParams[part.first] = part.second;
    }
    for (const std::pair<const std::string, std::string>& parameter : request.params)
    {
        // emplace keeps the first value of a parameter given twice.
        out.query.emplace(parameter.first, parameter.second);
    }

    std::string user{};
    if (ReadUser(request.get_header_value(std::string{user_header}), user) == UserCode::Ok)
    {
        out.user = user;
    }
    return out;
}

} // namespace

class HttpServer::Engine
{
public:
    explicit Engine(ServerSettings settings)
        : settings{std::move(settings)}
    {
        // The library's own options set SO_REUSEPORT, with which a second gateway could open the same port and
        // each would get some of the connections. SO_REUSEADDR alone lets a restarted gateway have its port back.
        server.set_socket_options([](socket_t socket)
            {
                httplib::set_socket_opt(socket, SOL_SOCKET, SO_REUSEADDR, 1);
            });
        // The server takes the queue as a plain pointer and deletes it itself.
        const std::size_t maxThreads = this->settings.maxStreams + request_threads;
        server.new_task_queue = [maxThreads]
            {
                return new httplib::ThreadPool{base_threads, maxThreads};
            };
        server.set_payload_max_length(max_request_bytes);
        server.set_default_headers({
            {"Cache-Control", "no-store"},
            {"Content-Security-Policy", "default-src 'self'; frame-ancestors 'none'"},
            {"Referrer-Policy", "no-referrer"},
            {"X-Content-Type-Options", "nosniff"},
            {"X-Frame-Options", "DENY"},
        });
        server.set_pre_routing_handler([this](const httplib::Request& request, httplib::Response& response)
            {
                return Admitted(request, response) ? httplib::Server::HandlerResponse::Unhandled
                                                   : httplib::Server::HandlerResponse::Handled;
            });
    }

    ~Engine()
    {
        Stop();
    }

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    void Handle(Method method, const std::string& pattern, HttpHandler handler)
    {
        // A handler that throws is answered with 500 here, so the library's thread goes on.
        httplib::Server::Handler wrapped = [method, handler](const httplib::Request& request,
                                                             httplib::Response& response)
        {
            HttpResponse answer{};
            try
            {
                handler(Converted(request, method), answer);
            }
            catch (const std::exception& error)
            {
                answer = HttpResponse{internal_error, std::string{text_type}, std::string{"Failed: "} + error.what()};
            }

            response.status = answer.status;
            for (const std::pair<std::string, std::string>& header : answer.headers)
            {
                response.set_header(header.first, header.second);
            }

            if (!answer.filePath.empty())
            {
                response.set_file_content(answer.filePath,
                                          answer.contentType.empty() ? std::string{text_type} : answer.contentType);
                return;
            }

            response.set_content(answer.body, answer.contentType.empty() ? std::string{text_type} : answer.contentType);
        };

        switch (method)
        {
        case Method::Get:
            server.Get(pattern, wrapped);
            return;
        case Method::Post:
            server.Post(pattern, wrapped);
            return;
        case Method::Put:
            server.Put(pattern, wrapped);
            return;
        case Method::Patch:
            server.Patch(pattern, wrapped);
            return;
        case Method::Delete:
            server.Delete(pattern, wrapped);
            return;
        }
    }

    void HandleStream(const std::string& pattern, StreamOpener opener)
    {
        server.Get(pattern, [this, opener](const httplib::Request& request, httplib::Response& response)
            {
                if (streams.fetch_add(1) >= settings.maxStreams)
                {
                    streams.fetch_sub(1);
                    Refuse(response, service_unavailable, "Too many open streams.");
                    return;
                }

                const StreamWriter writer = opener(Converted(request, Method::Get));
                response.set_chunked_content_provider(
                    std::string{event_stream_type},
                    [writer](std::size_t, httplib::DataSink& sink)
                    {
                        std::string out{};
                        if (!writer(out))
                        {
                            return false;
                        }
                        return sink.write(out.data(), out.size());
                    },
                    [this](bool) { streams.fetch_sub(1); });
            });
    }

    // The server cannot listen a second time, so it serves once: after Stop it stays stopped.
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
        serverThread = std::thread{[this] { server.listen_after_bind(); }};
        server.wait_until_ready();
        return StartCode::Ok;
    }

    void Stop()
    {
        if (!serverThread.joinable())
        {
            return;
        }

        server.stop();
        serverThread.join();
        port = 0;
    }

    int Port() const
    {
        return port;
    }

private:
    // Refuses, and answers, a request under another name, from another site, or without the name of who sends it.
    bool Admitted(const httplib::Request& request, httplib::Response& response) const
    {
        const std::string host = request.get_header_value("Host");
        if (!IsOwnHost(host, settings.hostNames, port))
        {
            Refuse(response, forbidden, NotServedText(host, settings.hostNames));
            return false;
        }

        if (request.method == "GET" || request.method == "HEAD")
        {
            return true;
        }

        const std::string origin = request.get_header_value("Origin");
        const bool ownOrigin = origin.rfind(origin_scheme, 0) == 0 &&
                               IsOwnHost(std::string_view{origin}.substr(origin_scheme.size()), settings.hostNames, port);
        if (!origin.empty() && !ownOrigin)
        {
            Refuse(response, forbidden, "Requests from other sites are refused.");
            return false;
        }

        std::string user{};
        const UserCode code = ReadUser(request.get_header_value(std::string{user_header}), user);
        if (code != UserCode::Ok)
        {
            Refuse(response, bad_request, UserProblem(code));
            return false;
        }
        return true;
    }

    ServerSettings settings;
    httplib::Server server;
    std::thread serverThread;
    bool started = false;
    std::atomic<int> port{0};
    std::atomic<std::size_t> streams{0};
};

HttpServer::HttpServer(ServerSettings settings)
    : engine{std::make_unique<Engine>(std::move(settings))}
{
}

HttpServer::~HttpServer() = default;

void HttpServer::Handle(Method method, const std::string& pattern, HttpHandler handler)
{
    engine->Handle(method, pattern, std::move(handler));
}

void HttpServer::HandleStream(const std::string& pattern, StreamOpener opener)
{
    engine->HandleStream(pattern, std::move(opener));
}

StartCode HttpServer::Start()
{
    return engine->Start();
}

void HttpServer::Stop()
{
    engine->Stop();
}

int HttpServer::Port() const
{
    return engine->Port();
}

} // namespace web_gateway
