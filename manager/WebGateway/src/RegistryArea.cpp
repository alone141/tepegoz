#include "Areas.hpp"
#include "ActionLog.hpp"
#include "ConfigSection.hpp"
#include "HttpServer.hpp"
#include "RegistryClient.hpp"
#include "ServiceRegistry.hpp"
#include "WebGateway.hpp"

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace web_gateway
{

namespace
{

constexpr int ok = 200;
constexpr int bad_request = 400;
constexpr int forbidden = 403;
constexpr int bad_gateway = 502;
constexpr int service_unavailable = 503;
constexpr int gateway_timeout = 504;
constexpr long long milliseconds_per_second = 1000;
constexpr std::string_view json_type = "application/json";
constexpr std::string_view null_json = "null";
constexpr std::string_view true_text = "true";
constexpr std::string_view ipv4_loopback_prefix = "127.";
constexpr std::string_view mapped_loopback_prefix = "::ffff:127.";
constexpr std::string_view ipv6_loopback = "::1";
// The gateway's own words for how a request went when the registry gave no answer to pass on. The registry's own
// are ok, refused and error.
constexpr std::string_view not_reachable = "notReachable";
constexpr std::string_view no_answer = "noAnswer";
constexpr std::string_view bad_answer = "badAnswer";
constexpr std::string_view bad_body = "badRequest";
constexpr std::string_view remote_refused = "remoteRefused";

// Where the registry is, and how long a request waits for its answer.
struct RegistryLink
{
    std::string endpoint;
    std::chrono::milliseconds timeout{};
};

// What came of one request to the registry, as the page is told it.
struct Relayed
{
    // ok, refused or error as the registry answered; otherwise one of the gateway's own words above.
    std::string status;
    // A sentence for a person: the registry's message, or the gateway's.
    std::string message;
    // What the registry found wrong with a change, one sentence each.
    std::vector<std::string> problems;
    // The registry's answer as a JSON object; empty without one.
    std::string reply;
    int httpStatus = ok;
};

enum class Permission
{
    Allowed,
    // From another machine, while the manager takes changes from its own machine only.
    RemoteRefused,
    // From another machine, and the registry did not tell whether that may change anything.
    NotLearned,
};

enum class BodyCode
{
    Ok,
    NotMapping,
    KeyNotTaken,
};

std::string StatusWord(service_registry::ReplyStatus status)
{
    return std::string{service_registry::StatusText(status)};
}

std::string OperationWord(service_registry::Operation operation)
{
    return std::string{service_registry::OperationName(operation)};
}

std::string TextOf(const config_section::ConfigValue& mapping, std::string_view key)
{
    const config_section::ConfigValue* value = config_section::FindValue(mapping, key);
    if (value == nullptr || value->kind == config_section::ValueKind::Null ||
        value->kind == config_section::ValueKind::Sequence || value->kind == config_section::ValueKind::Mapping)
    {
        return std::string{};
    }

    return value->text;
}

std::vector<std::string> TextsOf(const config_section::ConfigValue& mapping, std::string_view key)
{
    std::vector<std::string> texts{};
    const config_section::ConfigValue* value = config_section::FindValue(mapping, key);
    if (value == nullptr || value->kind != config_section::ValueKind::Sequence)
    {
        return texts;
    }

    for (const config_section::ConfigValue& item : value->children)
    {
        texts.push_back(item.text);
    }
    return texts;
}

std::string DurationText(std::chrono::milliseconds duration)
{
    if (duration.count() % milliseconds_per_second == 0)
    {
        return std::to_string(duration.count() / milliseconds_per_second) + " s";
    }

    return std::to_string(duration.count()) + " ms";
}

Relayed OwnAnswer(std::string_view status, std::string message, int httpStatus)
{
    Relayed relayed{};
    relayed.status = std::string{status};
    relayed.message = std::move(message);
    relayed.httpStatus = httpStatus;
    return relayed;
}

Relayed ReadAnswer(const registry_client::Answer& answer, const std::string& endpoint)
{
    const bool known = answer.status == StatusWord(service_registry::ReplyStatus::Ok) ||
                       answer.status == StatusWord(service_registry::ReplyStatus::Refused) ||
                       answer.status == StatusWord(service_registry::ReplyStatus::Error);
    config_section::ConfigValue reply{};
    std::string error{};
    if (!known || config_section::ParseConfigText(answer.json, reply, error) != config_section::LoadCode::Ok ||
        reply.kind != config_section::ValueKind::Mapping)
    {
        return OwnAnswer(bad_answer, "the answer from " + endpoint + " is not a service registry's answer", bad_gateway);
    }

    Relayed relayed{};
    relayed.status = answer.status;
    relayed.message = TextOf(reply, "message");
    relayed.problems = TextsOf(reply, "problems");
    // Written again, so that what the page gets is JSON whatever form of YAML the answer had.
    relayed.reply = service_registry::EmitJson(reply);
    relayed.httpStatus = answer.status == StatusWord(service_registry::ReplyStatus::Error) ? bad_request : ok;
    return relayed;
}

Relayed Ask(const RegistryLink& link, const std::vector<std::string>& frames)
{
    registry_client::Answer answer{};
    const registry_client::SendCode sent = registry_client::SendRequest(link.endpoint, frames, link.timeout, answer);
    if (sent == registry_client::SendCode::Answered)
    {
        return ReadAnswer(answer, link.endpoint);
    }

    if (sent == registry_client::SendCode::TimedOut)
    {
        return OwnAnswer(no_answer,
                         "no answer from the manager's service registry within " + DurationText(link.timeout) +
                             "; a change may have been made all the same",
                         gateway_timeout);
    }

    if (sent == registry_client::SendCode::BadAnswer)
    {
        return OwnAnswer(bad_answer, "the answer from " + link.endpoint + " is not a service registry's answer",
                         bad_gateway);
    }

    if (sent == registry_client::SendCode::BadEndpoint)
    {
        return OwnAnswer(not_reachable,
                         "the gateway is set to find the service registry at " + link.endpoint +
                             ", which is not an address it can connect to",
                         service_unavailable);
    }

    return OwnAnswer(not_reachable,
                     "the manager's service registry cannot be reached at " + link.endpoint +
                         ": the manager may not be running",
                     service_unavailable);
}

std::string RemoteRefusal(bool told)
{
    if (!told)
    {
        return "this browser is on another machine than the manager, and the manager does not tell whether it takes "
               "changes from other machines: it is older than this page, so nothing is changed from here. Make the "
               "change on the manager's machine, or restart the manager with the version that serves this page, "
               "after setting RemoteRegistration: true in the Tepegoz section of its tepegoz.yaml";
    }

    return "this browser is on another machine than the manager, and the manager takes changes to its services from "
           "its own machine only: its configuration has RemoteRegistration: false. To allow changes from other "
           "machines, set RemoteRegistration: true in the Tepegoz section of the manager's tepegoz.yaml and restart "
           "the manager; its service registry then takes changes from the network as well. Seeing what is "
           "registered needs neither";
}

// why is an out-parameter: what the page is told when the change may not be made, or when that cannot be told.
Permission ChangePermission(const RegistryLink& link, std::string_view address, Relayed& why)
{
    if (RegistryChangeAllowed(address, false))
    {
        return Permission::Allowed;
    }

    const Relayed version = Ask(link, {OperationWord(service_registry::Operation::Version)});
    if (version.status != StatusWord(service_registry::ReplyStatus::Ok))
    {
        why = version.reply.empty()
                  ? version
                  : OwnAnswer(bad_answer,
                              "the service registry did not tell whether it takes changes from other machines: " +
                                  version.message,
                              bad_gateway);
        return Permission::NotLearned;
    }

    const std::optional<bool> remoteRegistration = RemoteRegistrationOf(version.reply);
    if (RegistryChangeAllowed(address, remoteRegistration.value_or(false)))
    {
        return Permission::Allowed;
    }

    why = OwnAnswer(remote_refused, RemoteRefusal(remoteRegistration.has_value()), forbidden);
    return Permission::RemoteRefused;
}

// problem is a second out-parameter: why the body is not sent, worded for the page.
BodyCode ReadBody(std::string_view body, bool nameInPath, config_section::ConfigValue& out, std::string& problem)
{
    config_section::ConfigValue parsed{};
    std::string error{};
    if (config_section::ParseConfigText(body, parsed, error) != config_section::LoadCode::Ok ||
        parsed.kind != config_section::ValueKind::Mapping)
    {
        problem = "the request's body must be a JSON object with the registry's parameters";
        return BodyCode::NotMapping;
    }

    if (config_section::FindValue(parsed, "dryRun") != nullptr)
    {
        problem = "a dry run is asked for with ?dryRun=true, not in the body";
        return BodyCode::KeyNotTaken;
    }

    if (nameInPath && config_section::FindValue(parsed, "name") != nullptr)
    {
        problem = "the path names the service, so the body has no name";
        return BodyCode::KeyNotTaken;
    }

    out = parsed;
    return BodyCode::Ok;
}

// The registry's parameters: the name when the path gave it, the body's keys as they came, and the query's options.
std::string Parameters(std::string_view name, const config_section::ConfigValue& body, bool force, bool dryRun)
{
    service_registry::JsonObject parameters{};
    if (!name.empty())
    {
        parameters.AddText("name", name);
    }

    for (std::size_t i = 0; i < body.keys.size() && i < body.children.size(); ++i)
    {
        parameters.AddJson(body.keys[i], service_registry::EmitJson(body.children[i]));
    }

    if (force)
    {
        parameters.AddFlag("force", true);
    }

    if (dryRun)
    {
        parameters.AddFlag("dryRun", true);
    }

    return parameters.Text();
}

// How a change went, for the record of actions.
std::string OutcomeText(const Relayed& relayed)
{
    if (relayed.status == StatusWord(service_registry::ReplyStatus::Ok))
    {
        return "done: " + relayed.message;
    }

    if (relayed.status == StatusWord(service_registry::ReplyStatus::Refused))
    {
        return "refused by the manager: " + relayed.message;
    }

    if (relayed.status == StatusWord(service_registry::ReplyStatus::Error))
    {
        return "not understood by the manager: " + relayed.message;
    }

    if (relayed.status == remote_refused)
    {
        return "refused here: it came from another machine, and the manager does not take changes from other "
               "machines (RemoteRegistration)";
    }

    if (relayed.status == bad_body)
    {
        return "not sent: " + relayed.message;
    }

    if (relayed.status == no_answer)
    {
        return "no answer from the manager's service registry in time; it may have been done";
    }

    if (relayed.status == bad_answer)
    {
        return "the service registry's answer could not be read; it may have been done";
    }

    return "not sent: the manager's service registry cannot be reached";
}

std::string PathName(const HttpRequest& request)
{
    return request.pathParams.count("name") ? request.pathParams.at("name") : std::string{};
}

bool QueryFlag(const HttpRequest& request, const std::string& key)
{
    return request.query.count(key) && request.query.at(key) == true_text;
}

// The page's answer: how it went, the message and problems to show, and the registry's own answer.
service_registry::JsonObject PageObject(const Relayed& relayed)
{
    service_registry::JsonObject object{};
    object.AddText("status", relayed.status);
    object.AddText("message", relayed.message);
    object.AddTexts("problems", relayed.problems);
    object.AddJson("reply", relayed.reply.empty() ? null_json : std::string_view{relayed.reply});
    return object;
}

void Respond(HttpResponse& response, int status, const service_registry::JsonObject& object)
{
    response.status = status;
    response.contentType = std::string{json_type};
    response.body = object.Text();
}

// The list, and whether the browser that asks may change anything: from another machine only when the manager has
// RemoteRegistration: true.
void ServeList(const RegistryLink& link, const HttpRequest& request, HttpResponse& response)
{
    const Relayed list = Ask(link, {OperationWord(service_registry::Operation::List)});
    service_registry::JsonObject object = PageObject(list);
    if (list.status == StatusWord(service_registry::ReplyStatus::Ok))
    {
        Relayed why{};
        const bool allowed = ChangePermission(link, request.remoteAddress, why) == Permission::Allowed;
        service_registry::JsonObject changes{};
        changes.AddFlag("allowed", allowed);
        changes.AddText("message", allowed ? std::string{} : why.message);
        object.AddJson("changes", changes.Text());
    }

    Respond(response, list.httpStatus, object);
}

void ServeShow(const RegistryLink& link, const HttpRequest& request, HttpResponse& response)
{
    service_registry::JsonObject parameters{};
    parameters.AddText("name", PathName(request));
    const Relayed shown = Ask(link, {OperationWord(service_registry::Operation::Show), parameters.Text()});
    Respond(response, shown.httpStatus, PageObject(shown));
}

// Add takes the name in the body; replace, update and remove in the path. Remove takes no body. A dry run is asked
// for in the query, and so is force for remove.
void ServeChange(const RegistryLink& link, ActionLog& actions, service_registry::Operation operation,
                 const HttpRequest& request, HttpResponse& response)
{
    const bool add = operation == service_registry::Operation::Add;
    const bool remove = operation == service_registry::Operation::Remove;
    const bool dryRun = QueryFlag(request, "dryRun");
    const bool force = remove && QueryFlag(request, "force");

    config_section::ConfigValue body{};
    body.kind = config_section::ValueKind::Mapping;
    std::string problem{};
    const BodyCode read = remove ? BodyCode::Ok : ReadBody(request.body, !add, body, problem);
    const std::string name = add ? TextOf(body, "name") : PathName(request);
    const std::string what =
        OperationWord(operation) + (name.empty() ? std::string{} : " " + name) + (force ? " with force" : "");

    Relayed relayed{};
    if (read != BodyCode::Ok)
    {
        relayed = OwnAnswer(bad_body, problem, bad_request);
    }
    else if (ChangePermission(link, request.remoteAddress, relayed) == Permission::Allowed)
    {
        relayed = Ask(link, {OperationWord(operation), Parameters(add ? std::string{} : name, body, force, dryRun)});
    }

    if (!dryRun)
    {
        actions.Record(request.user, request.remoteAddress, what, OutcomeText(relayed));
    }

    Respond(response, relayed.httpStatus, PageObject(relayed));
}

// The requests that change something, with the operation each one sends.
struct ChangeRoute
{
    Method method;
    std::string_view pattern;
    service_registry::Operation operation;
};

constexpr ChangeRoute change_routes[] = {
    {Method::Post, "/api/registry", service_registry::Operation::Add},
    {Method::Put, "/api/registry/:name", service_registry::Operation::Replace},
    {Method::Patch, "/api/registry/:name", service_registry::Operation::Update},
    {Method::Delete, "/api/registry/:name", service_registry::Operation::Remove},
};

} // namespace

std::optional<bool> RemoteRegistrationOf(std::string_view versionJson)
{
    config_section::ConfigValue reply{};
    std::string error{};
    if (config_section::ParseConfigText(versionJson, reply, error) != config_section::LoadCode::Ok)
    {
        return std::nullopt;
    }

    const config_section::ConfigValue* value = config_section::FindValue(reply, "remoteRegistration");
    if (value == nullptr || value->kind != config_section::ValueKind::Boolean)
    {
        return std::nullopt;
    }

    return value->text == true_text;
}

bool RegistryChangeAllowed(std::string_view remoteAddress, bool remoteRegistration)
{
    const bool thisMachine = remoteAddress.starts_with(ipv4_loopback_prefix) || remoteAddress == ipv6_loopback ||
                             remoteAddress.starts_with(mapped_loopback_prefix);
    return thisMachine || remoteRegistration;
}

void AddRegistryArea(HttpServer& server, const Settings& settings, ActionLog& actions)
{
    const RegistryLink link{settings.registry, settings.registryTimeout};
    server.Handle(Method::Get, "/api/registry", [link](const HttpRequest& request, HttpResponse& response)
        {
            ServeList(link, request, response);
        });
    server.Handle(Method::Get, "/api/registry/:name", [link](const HttpRequest& request, HttpResponse& response)
        {
            ServeShow(link, request, response);
        });

    for (const ChangeRoute& route : change_routes)
    {
        const service_registry::Operation operation = route.operation;
        server.Handle(route.method, std::string{route.pattern},
                      [link, &actions, operation](const HttpRequest& request, HttpResponse& response)
            {
                ServeChange(link, actions, operation, request, response);
            });
    }
}

} // namespace web_gateway
