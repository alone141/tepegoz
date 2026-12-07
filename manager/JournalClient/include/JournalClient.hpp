#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace journal_server
{
struct JournalRequest;
struct ServiceCgroup;
} // namespace journal_server

namespace journal_client
{

constexpr std::string_view default_endpoint = "tcp://127.0.0.1:6670";
// The server gives journalctl 5 s, so its answer comes within this.
constexpr std::chrono::milliseconds default_timeout{7000};

enum class AnswerCode
{
    // The server answered "ok"; the payload is its output.
    Ok,
    // The server answered "error"; the payload is its reason.
    Refused,
    // No answer came within the timeout.
    NoAnswer,
    // The answer is not two frames, or its status is neither "ok" nor "error".
    BadReply,
    // The endpoint cannot be connected to, such as one without tcp://.
    BadEndpoint,
};

// One entry of journalctl -o json. Its texts are valid UTF-8.
struct JournalEntry
{
    // _PID; empty when the entry has none, or it is not a number.
    std::optional<int> pid;
    // MESSAGE. One that journalctl wrote as bytes is decoded as UTF-8, invalid bytes becoming U+FFFD.
    std::string message;
    // __CURSOR: a read after it gets the entries written after this one. Empty without one.
    std::string cursor;
    // __REALTIME_TIMESTAMP: when it was written, in µs since 1970 by the writer's clock; 0 without one.
    std::int64_t realtimeUs = 0;
    // The line journalctl -o short-iso shows for it, such as "2026-11-30T10:15:02 host ident[42]: message".
    std::string text;
    // PRIORITY, from 0 (emerg) to 7 (debug); empty when the entry has none, or it is not one of those.
    std::optional<int> priority;
    // _SYSTEMD_CGROUP, such as /system.slice/tepegoz.service/task_alpha; empty without one.
    std::string cgroup;
};

/**
 * @brief Read the entries in the output of journalctl -o json, one JSON object per line.
 * @param text The output. A line that is not a JSON object is skipped.
 * @return The entries, in order. The timestamps of their texts are in this process's local time.
 */
std::vector<JournalEntry> ParseJournalJson(std::string_view text);

/**
 * @brief Name the service, or the manager, whose cgroup an entry came from.
 * @param cgroup The entry's _SYSTEMD_CGROUP, such as /system.slice/tepegoz.service/task_alpha.
 * @return The name after task_ in the cgroup's last component: a service's ProcessName, or "pm" for the manager's
 *         own task_pm. std::nullopt for any other cgroup.
 */
std::optional<std::string> ServiceOfCgroup(std::string_view cgroup);

/**
 * @brief Read the payload of a "members" reply, as journal_server::FormatServiceCgroups() writes it.
 * @param payload The payload. A line of another shape is skipped.
 * @return One cgroup per service, in the order the payload first names them, each with its processes in order.
 */
std::vector<journal_server::ServiceCgroup> ParseMembers(std::string_view payload);

// Asks the manager's journal server. Each request opens a socket of its own on the client's context and closes it
// when it ends, so requests from several threads run at once, and one left without an answer leaves nothing behind.
class JournalClient
{
public:
    /**
     * @brief Keep where the journal server is and how long a request waits. Nothing is connected yet.
     * @param endpoint The server's ZeroMQ endpoint.
     * @param timeout How long a request waits for its answer.
     */
    explicit JournalClient(std::string endpoint = std::string{default_endpoint},
                           std::chrono::milliseconds timeout = default_timeout);

    /**
     * @brief Release the client's ZeroMQ context.
     */
    ~JournalClient();

    JournalClient(const JournalClient&) = delete;
    JournalClient& operator=(const JournalClient&) = delete;

    /**
     * @brief Take over the context and settings of @p other.
     * @param other Client to move from. Its requests then fail with BadEndpoint.
     */
    JournalClient(JournalClient&& other) noexcept;

    /**
     * @brief Release this client's context and take over the context and settings of @p other.
     * @param other Client to move from. Its requests then fail with BadEndpoint.
     * @return This client.
     */
    JournalClient& operator=(JournalClient&& other) noexcept;

    /**
     * @brief Send one request and wait for its answer.
     * @param frames The request's frames, such as {"version"}.
     * @param out Receives the payload on Ok, the server's reason on Refused, and what went wrong otherwise.
     * @return AnswerCode::Ok, otherwise the failure.
     */
    AnswerCode Ask(const std::vector<std::string>& frames, std::string& out) const;

    /**
     * @brief Ask the server for the version of its protocol.
     * @param out Receives the version in decimal on Ok, such as "2", and the reason otherwise.
     * @return AnswerCode::Ok, otherwise the failure.
     */
    AnswerCode ReadVersion(std::string& out) const;

    /**
     * @brief Ask for journal entries: the newest ones, or those after a cursor.
     * @param request Whose entries, how many, and the cursor of the last entry already read, or empty.
     * @param out Receives journalctl's -o json output on Ok, for ParseJournalJson(), and the reason otherwise.
     * @return AnswerCode::Ok, otherwise the failure.
     */
    AnswerCode ReadJournal(const journal_server::JournalRequest& request, std::string& out) const;

    /**
     * @brief Ask for systemctl status of the manager's unit.
     * @param out Receives what systemctl printed on Ok, and the reason otherwise.
     * @return AnswerCode::Ok, otherwise the failure.
     */
    AnswerCode ReadUnitStatus(std::string& out) const;

    /**
     * @brief Ask for the processes in every service's cgroup.
     * @param out Receives the payload on Ok, for ParseMembers(), and the reason otherwise.
     * @return AnswerCode::Ok, otherwise the failure.
     */
    AnswerCode ReadMembers(std::string& out) const;

private:
    struct Context;

    std::string endpoint;
    std::chrono::milliseconds timeout;
    std::unique_ptr<Context> context;
};

} // namespace journal_client
