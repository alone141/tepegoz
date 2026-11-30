#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace web_gateway
{

enum class StartCode;

enum class Method
{
    Get,
    Post,
    Put,
    Patch,
    Delete,
};

// A request as the gateway's handlers see it. The HTTP library's own types stay in HttpServer.cpp, so the library
// can be replaced there alone.
struct HttpRequest
{
    Method method = Method::Get;
    std::string path;
    std::string body;
    std::string remoteAddress;
    // The parts of the path that the pattern names with ":name".
    std::unordered_map<std::string, std::string> pathParams;
    // The query's parameters, the first value of each.
    std::unordered_map<std::string, std::string> query;
    // The name the person gave, from user_header. Every request that changes something has one; others may not.
    std::string user;
};

struct HttpResponse
{
    int status = 200;
    std::string contentType;
    std::string body;
    // More headers, such as Content-Disposition for a download.
    std::vector<std::pair<std::string, std::string>> headers{};
    // When set, the body is this file instead, read as it is sent, so a large file is not held in memory.
    std::string filePath{};
};

using HttpHandler = std::function<void(const HttpRequest&, HttpResponse&)>;
// Called again and again on the stream's own thread. It waits until it has something, appends it to out and returns
// true; it returns false to end the stream.
using StreamWriter = std::function<bool(std::string& out)>;
using StreamOpener = std::function<StreamWriter(const HttpRequest&)>;

// Where the server listens and whom it answers.
struct ServerSettings
{
    std::string listenAddress;
    // 0 takes a free port.
    int port = 0;
    // The names a request's Host header, and the Origin of a request that changes something, may give.
    std::vector<std::string> hostNames;
    std::size_t maxStreams = 0;
};

// Serves HTTP for the gateway. Requests whose Host is another name are refused. A request with another method than
// GET must give a name in user_header and, when it has an Origin, come from this gateway's own page.
class HttpServer
{
public:
    /**
     * @brief Keep the settings. Nothing is opened before Start.
     * @param settings Where to listen and whom to answer.
     */
    explicit HttpServer(ServerSettings settings);

    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    /**
     * @brief Answer requests of @p method whose path matches @p pattern. Call before Start.
     * @param method The request method.
     * @param pattern A path, where ":name" stands for one part of it, such as "/api/services/:name/start".
     * @param handler Called on one of the server's threads for each such request.
     */
    void Handle(Method method, const std::string& pattern, HttpHandler handler);

    /**
     * @brief Answer GET requests for @p pattern with a stream of server-sent events. Call before Start.
     * @param pattern The path.
     * @param opener Called once per stream for the writer that fills it.
     */
    void HandleStream(const std::string& pattern, StreamOpener opener);

    /**
     * @brief Open the port and begin serving.
     * @return StartCode::Ok, AlreadyStarted, or BindFailed when the address and port cannot be opened.
     */
    StartCode Start();

    // Stopping cannot fail, so it returns nothing.
    /**
     * @brief Close the port and wait for the server's threads. Streams end once their writer returns false.
     */
    void Stop();

    /**
     * @brief Return the port the server listens on.
     * @return The port, or 0 before a successful Start and after Stop.
     */
    int Port() const;

private:
    class Engine;

    std::unique_ptr<Engine> engine;
};

} // namespace web_gateway
