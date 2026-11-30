#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace broker_status
{

// Where the manager's broker publishes its status and events (MonitorSettings::statusEndpoint of NetworkManager).
constexpr std::string_view default_status_endpoint = "tcp://127.0.0.1:6669";
// The version of the JSON this reader knows. A message of another version is skipped rather than misread.
constexpr int status_version = 1;
constexpr std::string_view status_topic = "status";
constexpr std::string_view event_topic = "event";
// The follower keeps this many events, as the monitor GUI's event list does.
constexpr std::size_t max_events = 500;

// Times in these types are milliseconds since the Unix epoch, 0 for unknown. Names are as the broker's
// FormatIdentity() writes them.

// A connection that has sent a message, so the broker knows its name.
struct Dealer
{
    std::string name;
    std::string address;
    std::int64_t sinceMs = 0;
    std::uint64_t messages = 0;
    std::int64_t lastMessageMs = 0;
};

// A connection that has sent nothing yet, so its name is unknown. One that only receives stays like this.
struct UnnamedConnection
{
    std::string address;
    std::int64_t sinceMs = 0;
};

// The broker's status, published every second: who is connected, and what it forwarded since it started.
struct BrokerStatus
{
    std::string endpoint;
    std::int64_t startedMs = 0;
    std::int64_t nowMs = 0;
    std::uint64_t forwarded = 0;
    std::uint64_t notDelivered = 0;
    std::uint64_t rejected = 0;
    std::vector<Dealer> dealers;
    std::vector<UnnamedConnection> unnamed;
};

// One line of the broker's log with a mark, published as it is written.
struct BrokerEvent
{
    std::int64_t timeMs = 0;
    // verbose, debug, info, warning or error.
    std::string level;
    // joined, left, takeover, notDelivered, rejected, connected or closed.
    std::string kind;
    std::string name;
    std::string text;
};

enum class MessageKind
{
    Status,
    Event,
};

// One published message: the status or the event, as kind says. The other member is left empty.
struct BrokerMessage
{
    MessageKind kind = MessageKind::Status;
    BrokerStatus status;
    BrokerEvent event;
};

enum class ParseCode
{
    Ok,
    // Skipped, which is not an error: a topic this reader does not read.
    UnknownTopic,
    // Skipped, which is not an error: a newer broker. Reading it could misread it.
    OtherVersion,
    Malformed,
};

// A dealer's messages per second between two statuses.
struct DealerRate
{
    std::string name;
    // No figure for a dealer that is new, that reconnected (its since changed) or whose count went back.
    std::optional<double> perSecond;
};

enum class StartCode
{
    Ok,
    AlreadyStarted,
    BadEndpoint,
};

// An event and its place in the order the follower took them.
struct NumberedEvent
{
    // 1 for the first event a follower takes, one more for each after it.
    std::uint64_t sequence = 0;
    BrokerEvent event;
};

// What a follower has read, as it was at one moment.
struct Snapshot
{
    // The newest status; std::nullopt before the first.
    std::optional<BrokerStatus> status;
    // When the newest status came, on this machine's steady clock, for telling how long the broker has been quiet.
    std::chrono::steady_clock::time_point statusAt{};
    // How many statuses have come. A reader that saw this number has seen the newest status.
    std::uint64_t statuses = 0;
    // Each dealer's rate between the newest status and the one before it, in the order of status->dealers.
    std::vector<DealerRate> rates;
    // The broker's forwarded rate between the same two statuses.
    std::optional<double> forwardedRate;
    // The sequence of the newest event; 0 before the first.
    std::uint64_t lastEvent = 0;
    // Messages skipped: of a topic this reader does not read, or of another version.
    std::uint64_t skipped = 0;
    std::uint64_t malformed = 0;
    // Why the newest malformed message was, or why following could not start or ended; empty until then.
    std::string lastError;
    // From a successful Start until Stop, or until ZeroMQ fails while following; lastError then says why.
    bool following = false;
};

// reason is a second out-parameter: what is wrong with a malformed message, short enough for a log line.
/**
 * @brief Read one message the broker published, as its two frames.
 * @param topic The first frame: status_topic or event_topic.
 * @param payload The second frame: one JSON object.
 * @param out Receives the status or the event on success. It is left unchanged otherwise.
 * @param reason Receives why the message is malformed, such as "status misses or mistypes a field: totals".
 * @return ParseCode::Ok; UnknownTopic or OtherVersion for a message to skip, which is not an error; or Malformed.
 */
ParseCode ParseMessage(std::string_view topic, std::string_view payload, BrokerMessage& out, std::string& reason);

/**
 * @brief Work out how many messages per second each dealer sent between two statuses.
 * @param previous The status before, or nullptr when there is none.
 * @param current The newer status.
 * @return One rate per dealer of @p current, in its order. None has a figure without @p previous, or when the
 *         time of @p current is not later than that of @p previous.
 */
std::vector<DealerRate> MessageRates(const BrokerStatus* previous, const BrokerStatus& current);

/**
 * @brief Work out how many messages per second the broker forwarded between two statuses.
 * @param previous The status before, or nullptr when there is none.
 * @param current The newer status.
 * @return The rate; std::nullopt without @p previous, when time did not advance, or when the broker restarted in
 *         between (its started time changed).
 */
std::optional<double> ForwardedRate(const BrokerStatus* previous, const BrokerStatus& current);

/**
 * @brief Write a length of time as the monitor GUI does.
 * @param ms Milliseconds. A negative length counts as 0.
 * @return 45s, 12m 03s, 5h 07m or 2d 03h.
 */
std::string FormatAge(std::int64_t ms);

// Follows the broker's status and events on a thread of its own and keeps the newest status, its rates and the
// last max_events events. Latest and EventsAfter are safe to call from several threads at once, also while it
// follows; so are Start and Stop.
class BrokerFollower
{
public:
    /**
     * @brief Keep the endpoint, and whom to tell when something new has come. Nothing is opened before Start.
     * @param endpoint Where the broker publishes, such as default_status_endpoint.
     * @param changed Called on the follower's thread after it took new statuses or events, once Latest and
     *        EventsAfter return them: once for each burst, and not for messages skipped or malformed. Empty for
     *        nobody. It must return soon and must not call Stop.
     */
    explicit BrokerFollower(std::string endpoint = std::string{default_status_endpoint},
                            std::function<void()> changed = {});

    /**
     * @brief Stop following and close the socket.
     */
    ~BrokerFollower();

    BrokerFollower(const BrokerFollower&) = delete;
    BrokerFollower& operator=(const BrokerFollower&) = delete;

    /**
     * @brief Take over the follower of @p other, its thread and what it has read.
     * @param other Follower to move from. It is left with nothing and may only be destroyed or assigned to.
     */
    BrokerFollower(BrokerFollower&& other) noexcept;

    /**
     * @brief Stop this follower and take over the one of @p other.
     * @param other Follower to move from. It is left with nothing and may only be destroyed or assigned to.
     * @return This follower.
     */
    BrokerFollower& operator=(BrokerFollower&& other) noexcept;

    /**
     * @brief Connect to the endpoint and begin following. A follower follows once: after Stop it stays stopped.
     * @return StartCode::Ok, AlreadyStarted after an earlier successful Start, or BadEndpoint when ZeroMQ refuses
     *         the endpoint; Latest().lastError then says why, and Start may be called again.
     */
    StartCode Start();

    // Stopping cannot fail, so it returns nothing.
    /**
     * @brief Stop following and wait for the thread to end, which takes at most a few hundred ms. Does nothing
     *        before Start. What was read stays readable.
     */
    void Stop();

    /**
     * @brief Return what has been read so far.
     * @return A copy of the newest status, its rates, the counts and the last error.
     */
    Snapshot Latest() const;

    /**
     * @brief Return the events kept that came after the one numbered @p sequence.
     * @param sequence The sequence of the newest event the caller has; 0 for every event kept.
     * @return The events, oldest first. When the first one's sequence is more than @p sequence + 1, those between
     *         were dropped to keep max_events.
     */
    std::vector<NumberedEvent> EventsAfter(std::uint64_t sequence) const;

private:
    class Engine;

    // On the heap: the header names no ZeroMQ type, and the thread's object stays put when the follower moves.
    std::unique_ptr<Engine> engine;
};

} // namespace broker_status
