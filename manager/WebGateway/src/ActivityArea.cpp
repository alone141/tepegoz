#include "Areas.hpp"
#include "ActionLog.hpp"
#include "HttpServer.hpp"

#include <string>

namespace web_gateway
{

void AddActivityArea(HttpServer& server, const ActionLog& actions)
{
    server.Handle(Method::Get, "/api/actions", [&actions](const HttpRequest&, HttpResponse& response)
        {
            response.contentType = "application/json";
            response.body = actions.Json();
        });
}

} // namespace web_gateway
