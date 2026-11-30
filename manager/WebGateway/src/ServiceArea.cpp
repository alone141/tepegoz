#include "Areas.hpp"
#include "HttpServer.hpp"
#include "ServiceHistory.hpp"
#include "ServiceRegistry.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

namespace web_gateway
{

namespace
{

constexpr int bad_request = 400;
constexpr int not_found = 404;
constexpr std::string_view json_type = "application/json";

void Refuse(HttpResponse& response, int status, std::string_view error)
{
    service_registry::JsonObject object{};
    object.AddText("error", error);
    response.status = status;
    response.contentType = std::string{json_type};
    response.body = object.Text();
}

} // namespace

void AddServiceArea(HttpServer& server, const ServiceHistory& history)
{
    server.Handle(Method::Get, "/api/history", [&history](const HttpRequest& request, HttpResponse& response)
        {
            const std::string name = request.query.count("name") ? request.query.at("name") : std::string{};
            if (name.empty())
            {
                Refuse(response, bad_request, "Name the service: /api/history?name=NAME.");
                return;
            }

            const std::optional<std::string> json = history.Json(name, std::chrono::steady_clock::now());
            if (!json.has_value())
            {
                Refuse(response, not_found, "The manager reports no service of this name.");
                return;
            }

            response.contentType = std::string{json_type};
            response.body = json.value();
        });

    // Every service at once, for the Usage view, which compares them as Göz's "Resource usage" window does.
    server.Handle(Method::Get, "/api/usage", [&history](const HttpRequest&, HttpResponse& response)
        {
            response.contentType = std::string{json_type};
            response.body = history.AllJson(std::chrono::steady_clock::now());
        });
}

} // namespace web_gateway
