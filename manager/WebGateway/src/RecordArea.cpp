#include "Areas.hpp"
#include "ActionLog.hpp"
#include "ConfigSection.hpp"
#include "HttpServer.hpp"
#include "LogRecorder.hpp"
#include "ReportFeed.hpp"
#include "ServiceRegistry.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace web_gateway
{

namespace
{

constexpr int ok = 200;
constexpr int bad_request = 400;
constexpr int not_found = 404;
constexpr int conflict = 409;
constexpr int internal_error = 500;
constexpr int service_unavailable = 503;
constexpr std::string_view json_type = "application/json";
constexpr std::string_view text_type = "text/plain; charset=utf-8";
constexpr std::string_view hex_digits = "0123456789ABCDEF";
// Bytes a file name keeps as they are in filename*, as RFC 8187 has them.
constexpr std::string_view attr_characters = "!#$&+-.^_`|~";
constexpr unsigned char first_printable = 0x20;
constexpr unsigned char last_printable = 0x7e;

void Answer(HttpResponse& response, int status, std::string_view error)
{
    service_registry::JsonObject object{};
    object.AddText("error", error);
    response.status = status;
    response.contentType = std::string{json_type};
    response.body = object.Text();
}

std::string PathPart(const HttpRequest& request, const std::string& name)
{
    const auto found = request.pathParams.find(name);
    return found != request.pathParams.end() ? found->second : std::string{};
}

// The page only needs to know that the body cannot be read: one message covers every way it can be wrong.
bool ReadChoice(std::string_view body, RecordChoice& out)
{
    config_section::ConfigValue document{};
    std::string error{};
    if (config_section::ParseConfigText(body, document, error) != config_section::LoadCode::Ok ||
        document.kind != config_section::ValueKind::Mapping)
    {
        return false;
    }

    RecordChoice choice{};
    const config_section::ConfigValue* manager = config_section::FindValue(document, "manager");
    if (manager != nullptr)
    {
        if (manager->kind != config_section::ValueKind::Boolean)
        {
            return false;
        }
        choice.manager = manager->text == "true";
    }

    const config_section::ConfigValue* services = config_section::FindValue(document, "services");
    if (services != nullptr)
    {
        if (services->kind != config_section::ValueKind::Sequence)
        {
            return false;
        }

        for (const config_section::ConfigValue& service : services->children)
        {
            if (service.kind != config_section::ValueKind::String)
            {
                return false;
            }
            choice.services.push_back(service.text);
        }
    }

    out = std::move(choice);
    return true;
}

// What a recording follows, as the activity list shows it: "record the manager, steady".
std::string ChoiceText(const RecordChoice& choice)
{
    std::string text{"record"};
    std::string separator{" "};
    if (choice.manager)
    {
        text += separator + "the manager";
        separator = ", ";
    }

    for (const std::string& service : choice.services)
    {
        text += separator + service;
        separator = ", ";
    }
    return text;
}

// attachment, with the name as it is in filename* and, for a browser that reads only filename, with '_' for each
// byte that is not printable ASCII or would end the quoted text.
std::string Attachment(std::string_view file)
{
    std::string plain{};
    std::string encoded{};
    for (const char c : file)
    {
        const unsigned char byte = static_cast<unsigned char>(c);
        const bool printable = byte >= first_printable && byte <= last_printable;
        plain += printable && c != '"' && c != '\\' ? c : '_';
        const bool kept = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                          attr_characters.find(c) != std::string_view::npos;
        if (kept)
        {
            encoded += c;
        }
        else
        {
            encoded += '%';
            encoded += hex_digits[byte >> 4];
            encoded += hex_digits[byte & 0x0f];
        }
    }

    return "attachment; filename=\"" + plain + "\"; filename*=UTF-8''" + encoded;
}

} // namespace

void AddRecordArea(HttpServer& server, const ReportFeed& feed, LogRecorder& recorder, ActionLog& actions)
{
    server.Handle(Method::Get, "/api/records", [&recorder](const HttpRequest&, HttpResponse& response)
        {
            response.contentType = std::string{json_type};
            response.body = recorder.Json();
        });

    server.Handle(Method::Post, "/api/records/start",
                  [&feed, &recorder, &actions](const HttpRequest& request, HttpResponse& response)
        {
            RecordChoice choice{};
            if (!ReadChoice(request.body, choice))
            {
                Answer(response, bad_request,
                       "Say what to record as JSON: {\"manager\": true, \"services\": [\"name\", ...]}.");
                return;
            }

            // Only services the manager reports, as for commands.
            for (const std::string& service : choice.services)
            {
                if (!feed.HasService(service))
                {
                    Answer(response, not_found, "The manager reports no service named " + service + ".");
                    return;
                }
            }

            std::string out{};
            const RecordCode code = recorder.StartRecording(choice, request.user, out);
            switch (code)
            {
            case RecordCode::Off:
                Answer(response, service_unavailable,
                       "Recording is off: start tepegoz web with --records DIR to record into DIR.");
                return;
            case RecordCode::NothingChosen:
            case RecordCode::BadName:
                Answer(response, bad_request, "Nothing recorded: " + out + ".");
                return;
            case RecordCode::Ok:
            case RecordCode::AlreadyRecording:
            case RecordCode::NotRecording:
            case RecordCode::FolderFailed:
                break;
            }

            const bool started = code == RecordCode::Ok;
            actions.Record(request.user, request.remoteAddress, ChoiceText(choice),
                           started ? "recording into " + out : "not recording: " + out);
            if (!started)
            {
                Answer(response, code == RecordCode::AlreadyRecording ? conflict : internal_error,
                       "Not recording: " + out + ".");
                return;
            }

            service_registry::JsonObject object{};
            object.AddText("id", out);
            object.AddText("text", "Recording into " + out);
            response.status = ok;
            response.contentType = std::string{json_type};
            response.body = object.Text();
        });

    server.Handle(Method::Post, "/api/records/stop", [&recorder, &actions](const HttpRequest& request,
                                                                          HttpResponse& response)
        {
            std::string out{};
            const RecordCode code = recorder.StopRecording(request.user, out);
            const bool stopped = code == RecordCode::Ok;
            actions.Record(request.user, request.remoteAddress, "stop recording",
                           stopped ? "stopped " + out : "not stopped: " + out);
            if (!stopped)
            {
                Answer(response, conflict, "Nothing stopped: " + out + ".");
                return;
            }

            service_registry::JsonObject object{};
            object.AddText("id", out);
            object.AddText("text", "Stopped " + out);
            response.status = ok;
            response.contentType = std::string{json_type};
            response.body = object.Text();
        });

    // Only a file the recorder's own listing has; the path is built from the listing's names, never the request's.
    server.Handle(Method::Get, "/api/records/:id/:file", [&recorder](const HttpRequest& request, HttpResponse& response)
        {
            const std::string file = PathPart(request, "file");
            const std::optional<std::string> path = recorder.FilePath(PathPart(request, "id"), file);
            if (!path.has_value())
            {
                Answer(response, not_found, "There is no such recording or file.");
                return;
            }

            response.contentType = std::string{text_type};
            response.filePath = path.value();
            response.headers.emplace_back("Content-Disposition", Attachment(file));
        });
}

} // namespace web_gateway
