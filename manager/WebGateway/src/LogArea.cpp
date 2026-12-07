#include "Areas.hpp"
#include "HttpServer.hpp"
#include "JournalClient.hpp"
#include "JournalServer.hpp"
#include "ServiceRegistry.hpp"
#include "StatusTable.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace web_gateway
{

namespace
{

constexpr int ok = 200;
constexpr int bad_request = 400;
constexpr int internal_error = 500;
constexpr int bad_gateway = 502;
constexpr int gateway_timeout = 504;
constexpr std::string_view json_type = "application/json";
constexpr std::string_view null_json = "null";
constexpr std::string_view decimal_digits = "0123456789";

// What is wrong with the query of a journal read.
enum class QueryCode
{
    Ok,
    UnknownKind,
    NoService,
    BadPid,
    BadServiceList,
    BadLines,
};

std::string QueryValue(const HttpRequest& request, const std::string& key)
{
    return request.query.count(key) ? request.query.at(key) : std::string{};
}

// Decimal digits only, as the journal server takes a pid or a line count.
bool ReadWholeNumber(std::string_view text, int& out)
{
    if (text.empty() || text.find_first_not_of(decimal_digits) != std::string_view::npos)
    {
        return false;
    }

    const std::from_chars_result read = std::from_chars(text.data(), text.data() + text.size(), out);
    return read.ec == std::errc{} && read.ptr == text.data() + text.size();
}

// Names separated by single commas, such as "alpha,beta,pm": none of them empty. The journal server checks each name.
bool IsNameList(std::string_view list)
{
    return !list.empty() && list.front() != ',' && list.back() != ',' && list.find(",,") == std::string_view::npos;
}

QueryCode ReadJournalQuery(const HttpRequest& request, journal_server::JournalRequest& out)
{
    journal_server::JournalRequest read{};
    const std::string kind = QueryValue(request, "kind");
    const std::string value = QueryValue(request, "value");
    if (kind == "manager")
    {
        read.kind = journal_server::TargetKind::Manager;
    }
    else if (kind == "service")
    {
        if (value.empty())
        {
            return QueryCode::NoService;
        }

        read.kind = journal_server::TargetKind::Service;
        read.value = value;
    }
    else if (kind == "pid")
    {
        int pid = 0;
        if (!ReadWholeNumber(value, pid) || pid <= 0)
        {
            return QueryCode::BadPid;
        }

        read.kind = journal_server::TargetKind::Pid;
        read.value = std::to_string(pid);
    }
    else if (kind == "services")
    {
        if (!IsNameList(value))
        {
            return QueryCode::BadServiceList;
        }

        read.kind = journal_server::TargetKind::Services;
        read.value = value;
    }
    else
    {
        return QueryCode::UnknownKind;
    }

    // Without lines, the server's default; it reads at least 1 and at most journal_server::max_lines, or
    // journal_server::max_services_lines for services.
    const std::string lines = QueryValue(request, "lines");
    if (!lines.empty() && !ReadWholeNumber(lines, read.lines))
    {
        return QueryCode::BadLines;
    }

    read.afterCursor = QueryValue(request, "cursor");
    out = std::move(read);
    return QueryCode::Ok;
}

std::string_view QueryProblem(QueryCode code)
{
    switch (code)
    {
    case QueryCode::Ok:
        return "";
    case QueryCode::UnknownKind:
        return "Say whose journal to read: kind is manager, service, pid or services.";
    case QueryCode::NoService:
        return "A service's journal needs the service's name as value.";
    case QueryCode::BadPid:
        return "A process's journal needs its pid as value: a whole number above 0.";
    case QueryCode::BadServiceList:
        return "The services' journal needs their names as value, separated by single commas, such as alpha,beta,pm.";
    case QueryCode::BadLines:
        return "lines is the number of entries to read: a whole number.";
    }
    return "The request cannot be read.";
}

std::string_view OutcomeWord(journal_client::AnswerCode code)
{
    switch (code)
    {
    case journal_client::AnswerCode::Ok:
        return "ok";
    case journal_client::AnswerCode::Refused:
        return "refused";
    case journal_client::AnswerCode::NoAnswer:
        return "noAnswer";
    case journal_client::AnswerCode::BadReply:
        return "badReply";
    case journal_client::AnswerCode::BadEndpoint:
        return "badEndpoint";
    }
    return "noAnswer";
}

// The journal server is the gateway's upstream: its refusal and an answer of another shape are a bad gateway, its
// silence a gateway timeout. An endpoint that cannot be connected to is the gateway's own setting.
int OutcomeStatus(journal_client::AnswerCode code)
{
    switch (code)
    {
    case journal_client::AnswerCode::Ok:
        return ok;
    case journal_client::AnswerCode::Refused:
    case journal_client::AnswerCode::BadReply:
        return bad_gateway;
    case journal_client::AnswerCode::NoAnswer:
        return gateway_timeout;
    case journal_client::AnswerCode::BadEndpoint:
        return internal_error;
    }
    return gateway_timeout;
}

// A sentence for the page; detail is the client's own account.
std::string OutcomeText(journal_client::AnswerCode code, const std::string& detail)
{
    switch (code)
    {
    case journal_client::AnswerCode::Ok:
        return "";
    case journal_client::AnswerCode::Refused:
        return "The manager's journal server could not read it: " + detail;
    case journal_client::AnswerCode::NoAnswer:
        return "The manager's journal server does not answer. Is the manager running?";
    case journal_client::AnswerCode::BadReply:
        return "Something other than the manager's journal server answered on its port.";
    case journal_client::AnswerCode::BadEndpoint:
        return "The gateway's journal endpoint cannot be used: " + detail;
    }
    return detail;
}

void AnswerJson(HttpResponse& response, int status, std::string body)
{
    response.status = status;
    response.contentType = std::string{json_type};
    response.body = std::move(body);
}

void AnswerProblem(HttpResponse& response, int status, std::string_view outcome, std::string_view error,
                   std::string_view detail)
{
    service_registry::JsonObject object{};
    object.AddText("outcome", outcome);
    object.AddText("error", error);
    object.AddText("detail", detail);
    AnswerJson(response, status, object.Text());
}

void AnswerFailure(HttpResponse& response, journal_client::AnswerCode code, const std::string& detail)
{
    AnswerProblem(response, OutcomeStatus(code), OutcomeWord(code), OutcomeText(code, detail), detail);
}

std::string NumberOrNull(bool known, long long value)
{
    return known ? std::to_string(value) : std::string{null_json};
}

std::string EntryJson(const journal_client::JournalEntry& entry)
{
    service_registry::JsonObject object{};
    object.AddText("text", entry.text);
    object.AddText("cursor", entry.cursor);
    object.AddJson("pid", NumberOrNull(entry.pid.has_value(), entry.pid.value_or(0)));
    object.AddJson("timeUs", NumberOrNull(entry.realtimeUs != 0, entry.realtimeUs));
    return object.Text();
}

// The cursor to read on from: the newest entry's, or the one asked after when none came.
std::string NewestCursor(const std::vector<journal_client::JournalEntry>& entries, const std::string& afterCursor)
{
    std::string newest = afterCursor;
    for (const journal_client::JournalEntry& entry : entries)
    {
        if (!entry.cursor.empty())
        {
            newest = entry.cursor;
        }
    }

    return newest;
}

// The entries, and the cursor to read on from.
std::string JournalJson(const std::vector<journal_client::JournalEntry>& entries, const std::string& afterCursor)
{
    std::string list{"["};
    for (const journal_client::JournalEntry& entry : entries)
    {
        list += (list.size() > 1 ? "," : "") + EntryJson(entry);
    }
    list += "]";

    service_registry::JsonObject object{};
    object.AddJson("entries", list);
    object.AddText("cursor", NewestCursor(entries, afterCursor));
    return object.Text();
}

// An entry of a services read, with whose it is: the service, "pm" for the manager, or null. It has no text and no
// cursor, as such an answer holds up to journal_server::max_services_lines entries and the page reads on from the
// answer's cursor.
std::string ServicesEntryJson(const journal_client::JournalEntry& entry)
{
    const std::optional<std::string> service = journal_client::ServiceOfCgroup(entry.cgroup);
    service_registry::JsonObject object{};
    object.AddJson("service", service.has_value() ? service_registry::JsonString(*service) : std::string{null_json});
    object.AddJson("pid", NumberOrNull(entry.pid.has_value(), entry.pid.value_or(0)));
    object.AddJson("timeUs", NumberOrNull(entry.realtimeUs != 0, entry.realtimeUs));
    object.AddJson("priority", NumberOrNull(entry.priority.has_value(), entry.priority.value_or(0)));
    object.AddText("message", entry.message);
    return object.Text();
}

// The answer to a services read. full: it holds as many entries as were asked for, so more may be waiting and the page
// asks again at once.
std::string ServicesJson(const std::vector<journal_client::JournalEntry>& entries, const std::string& afterCursor,
                         int linesAsked)
{
    std::string list{"["};
    for (const journal_client::JournalEntry& entry : entries)
    {
        if (list.size() > 1)
        {
            list += ',';
        }

        list += ServicesEntryJson(entry);
    }
    list += "]";

    service_registry::JsonObject object{};
    object.AddJson("entries", list);
    object.AddText("cursor", NewestCursor(entries, afterCursor));
    object.AddFlag("full", entries.size() == static_cast<std::size_t>(linesAsked));
    return object.Text();
}

// A process that has gone, or a kernel thread, has no resident memory: its text is null, as Göz shows none.
std::string MemberJson(const journal_server::CgroupMember& member)
{
    const std::uint64_t rss = member.rssBytes;
    const std::string rssText = rss > 0 ? service_registry::JsonString(status_table::FormatBytes(rss))
                                        : std::string{null_json};
    service_registry::JsonObject object{};
    object.AddNumber("pid", member.pid);
    object.AddText("comm", member.comm);
    object.AddJson("rssBytes", std::to_string(rss));
    object.AddJson("rss", rssText);
    object.AddText("cmdline", member.cmdline);
    return object.Text();
}

std::string MembersJson(const std::vector<journal_server::ServiceCgroup>& cgroups)
{
    std::string list{"["};
    for (const journal_server::ServiceCgroup& cgroup : cgroups)
    {
        std::string processes{"["};
        for (const journal_server::CgroupMember& member : cgroup.members)
        {
            processes += (processes.size() > 1 ? "," : "") + MemberJson(member);
        }
        processes += "]";

        service_registry::JsonObject object{};
        object.AddText("name", cgroup.name);
        object.AddJson("processes", processes);
        list += (list.size() > 1 ? "," : "") + object.Text();
    }
    list += "]";

    service_registry::JsonObject object{};
    object.AddJson("cgroups", list);
    return object.Text();
}

} // namespace

void AddLogArea(HttpServer& server, const journal_client::JournalClient& journal)
{
    server.Handle(Method::Get, "/api/journal", [&journal](const HttpRequest& request, HttpResponse& response)
        {
            journal_server::JournalRequest read{};
            const QueryCode code = ReadJournalQuery(request, read);
            if (code != QueryCode::Ok)
            {
                AnswerProblem(response, bad_request, "badRequest", QueryProblem(code), "");
                return;
            }

            std::string out{};
            const journal_client::AnswerCode answer = journal.ReadJournal(read, out);
            if (answer != journal_client::AnswerCode::Ok)
            {
                AnswerFailure(response, answer, out);
                return;
            }

            const std::vector<journal_client::JournalEntry> entries = journal_client::ParseJournalJson(out);
            if (read.kind == journal_server::TargetKind::Services)
            {
                // The line count the journal server used.
                const int linesAsked = std::clamp(read.lines, 1, journal_server::max_services_lines);
                AnswerJson(response, ok, ServicesJson(entries, read.afterCursor, linesAsked));
                return;
            }

            AnswerJson(response, ok, JournalJson(entries, read.afterCursor));
        });

    server.Handle(Method::Get, "/api/unit-status", [&journal](const HttpRequest&, HttpResponse& response)
        {
            std::string out{};
            const journal_client::AnswerCode answer = journal.ReadUnitStatus(out);
            if (answer != journal_client::AnswerCode::Ok)
            {
                AnswerFailure(response, answer, out);
                return;
            }

            service_registry::JsonObject object{};
            object.AddText("text", out);
            AnswerJson(response, ok, object.Text());
        });

    server.Handle(Method::Get, "/api/members", [&journal](const HttpRequest&, HttpResponse& response)
        {
            std::string out{};
            const journal_client::AnswerCode answer = journal.ReadMembers(out);
            if (answer != journal_client::AnswerCode::Ok)
            {
                AnswerFailure(response, answer, out);
                return;
            }

            AnswerJson(response, ok, MembersJson(journal_client::ParseMembers(out)));
        });
}

} // namespace web_gateway
