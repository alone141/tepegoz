#include "Areas.hpp"
#include "EventStream.hpp"
#include "HttpServer.hpp"
#include "PageFiles.hpp"
#include "ReportFeed.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace web_gateway
{

namespace
{

constexpr int service_unavailable = 503;
constexpr std::string_view json_type = "application/json";
constexpr std::string_view index_file = "index.html";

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

    if (name.ends_with(".svg"))
    {
        return "image/svg+xml";
    }

    return "application/octet-stream";
}

} // namespace

void AddStatusArea(HttpServer& server, const ReportFeed& feed, const EventStream& stream)
{
    for (const PageFile& file : PageFiles())
    {
        const std::string path = file.name == index_file ? std::string{"/"} : "/" + std::string{file.name};
        server.Handle(Method::Get, path, [file](const HttpRequest&, HttpResponse& response)
            {
                response.contentType = std::string{ContentType(file.name)};
                response.body = std::string{file.content};
            });
    }

    server.Handle(Method::Get, "/api/services", [&feed](const HttpRequest&, HttpResponse& response)
        {
            response.contentType = std::string{json_type};
            const std::optional<std::string> json = feed.NewestJson();
            if (!json.has_value())
            {
                response.status = service_unavailable;
                response.body = "{\"error\":\"No report from the manager yet\"}";
                return;
            }

            response.body = json.value();
        });

    server.HandleStream("/api/events", [&stream](const HttpRequest&) { return stream.Open(); });
}

} // namespace web_gateway
