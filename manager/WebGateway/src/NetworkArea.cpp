#include "Areas.hpp"
#include "HttpServer.hpp"
#include "NetworkFeed.hpp"

#include <string>

namespace web_gateway
{

void AddNetworkArea(HttpServer& server, const NetworkFeed& network)
{
    // Also before the first status: the answer then says whether the broker is followed, and why not.
    server.Handle(Method::Get, "/api/network", [&network](const HttpRequest&, HttpResponse& response)
        {
            response.contentType = "application/json";
            response.body = network.Json();
        });
}

} // namespace web_gateway
