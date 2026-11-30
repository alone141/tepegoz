#include "Areas.hpp"
#include "ActionLog.hpp"
#include "CommandSender.hpp"
#include "HttpServer.hpp"
#include "ReportFeed.hpp"
#include "ServiceRegistry.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace web_gateway
{

namespace
{

constexpr int ok = 200;
constexpr int not_found = 404;
constexpr int service_unavailable = 503;
constexpr int gateway_timeout = 504;
constexpr std::string_view json_type = "application/json";

std::optional<ServiceCommand> CommandNamed(std::string_view word)
{
    if (word == "start")
    {
        return ServiceCommand::Start;
    }

    if (word == "stop")
    {
        return ServiceCommand::Stop;
    }

    if (word == "restart")
    {
        return ServiceCommand::Restart;
    }

    return std::nullopt;
}

std::string_view AnswerWord(CommandAnswer answer)
{
    switch (answer)
    {
    case CommandAnswer::Accepted:
        return "accepted";
    case CommandAnswer::Refused:
        return "refused";
    case CommandAnswer::NoAnswer:
        return "noAnswer";
    case CommandAnswer::NotSent:
        return "notSent";
    }
    return "notSent";
}

std::string_view AnswerText(CommandAnswer answer)
{
    switch (answer)
    {
    case CommandAnswer::Accepted:
        return "accepted by the manager";
    case CommandAnswer::Refused:
        return "refused by the manager: not possible now";
    case CommandAnswer::NoAnswer:
        return "no answer from the manager in time; it may not have arrived";
    case CommandAnswer::NotSent:
        return "not sent: the manager's broker cannot be reached";
    }
    return "not sent";
}

int AnswerStatus(CommandAnswer answer)
{
    switch (answer)
    {
    case CommandAnswer::Accepted:
    case CommandAnswer::Refused:
        return ok;
    case CommandAnswer::NoAnswer:
        return gateway_timeout;
    case CommandAnswer::NotSent:
        return service_unavailable;
    }
    return service_unavailable;
}

void Answer(HttpResponse& response, int status, std::string_view error)
{
    service_registry::JsonObject object{};
    object.AddText("error", error);
    response.status = status;
    response.contentType = std::string{json_type};
    response.body = object.Text();
}

} // namespace

void AddCommandArea(HttpServer& server, const ReportFeed& feed, const CommandSender& sender, ActionLog& actions)
{
    server.Handle(Method::Post, "/api/services/:name/:command",
                  [&feed, &sender, &actions](const HttpRequest& request, HttpResponse& response)
        {
            const std::string name = request.pathParams.count("name") ? request.pathParams.at("name") : std::string{};
            const std::string word =
                request.pathParams.count("command") ? request.pathParams.at("command") : std::string{};
            const std::optional<ServiceCommand> command = CommandNamed(word);
            if (!command.has_value())
            {
                Answer(response, not_found, "There is no such command: start, stop and restart are.");
                return;
            }

            // Only a service the manager reports: also keeps out "all", which would mean every service.
            if (!feed.HasService(name))
            {
                Answer(response, not_found, "The manager reports no service of this name.");
                return;
            }

            const CommandAnswer answer = sender.Send(command.value(), name);
            actions.Record(request.user, request.remoteAddress, word + " " + name, std::string{AnswerText(answer)});

            service_registry::JsonObject object{};
            object.AddText("service", name);
            object.AddText("command", word);
            object.AddText("outcome", AnswerWord(answer));
            object.AddText("text", AnswerText(answer));
            response.status = AnswerStatus(answer);
            response.contentType = std::string{json_type};
            response.body = object.Text();
        });
}

} // namespace web_gateway
