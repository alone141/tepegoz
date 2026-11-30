#include "BrokerStatus.hpp"

#include "ConfigSection.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <zmq.hpp>
#include <zmq_addon.hpp>

namespace broker_status
{

namespace
{

using Clock = std::chrono::steady_clock;

// How often the thread looks whether it is asked to stop.
constexpr std::chrono::milliseconds poll_step{200};
constexpr std::size_t message_frames = 2;
constexpr std::string_view json_blanks = " \t\r\n";
constexpr std::int64_t ms_per_second = 1000;
constexpr std::int64_t seconds_per_minute = 60;
constexpr std::int64_t seconds_per_hour = 60 * seconds_per_minute;
constexpr std::int64_t seconds_per_day = 24 * seconds_per_hour;

// Reads the fields of one JSON object. The first field that is missing or of another kind is named in missing, by
// its path from the top of the message; from then on nothing more is read.
class Fields
{
public:
    Fields(const config_section::ConfigValue& object, std::string path, std::string& missing)
        : object{object}
        , path{std::move(path)}
        , missing{missing}
    {
        if (this->missing.empty() && object.kind != config_section::ValueKind::Mapping)
        {
            this->missing = this->path;
        }
    }

    void Text(std::string_view key, std::string& out)
    {
        const config_section::ConfigValue* value = Find(key, config_section::ValueKind::String);
        if (value != nullptr)
        {
            out = value->text;
        }
    }

    template <typename Number>
    void Whole(std::string_view key, Number& out)
    {
        const config_section::ConfigValue* value = Find(key, config_section::ValueKind::Integer);
        if (value == nullptr)
        {
            return;
        }

        const std::string& text = value->text;
        const std::from_chars_result read = std::from_chars(text.data(), text.data() + text.size(), out);
        if (read.ec != std::errc{} || read.ptr != text.data() + text.size())
        {
            missing = PathOf(key);
        }
    }

    // nullptr when the field is missing, of another kind, or an earlier one was.
    const config_section::ConfigValue* Find(std::string_view key, config_section::ValueKind kind)
    {
        if (!missing.empty())
        {
            return nullptr;
        }

        const config_section::ConfigValue* value = config_section::FindValue(object, key);
        if (value == nullptr || value->kind != kind)
        {
            missing = PathOf(key);
            return nullptr;
        }

        return value;
    }

private:
    std::string PathOf(std::string_view key) const
    {
        return path.empty() ? std::string{key} : path + "." + std::string{key};
    }

    const config_section::ConfigValue& object;
    std::string path;
    std::string& missing;
};

// fkYAML also reads a mapping in YAML's block style, and one whose closing brace is missing, as in a message cut
// short. Neither is a JSON object.
bool IsBraced(std::string_view payload)
{
    const std::size_t first = payload.find_first_not_of(json_blanks);
    const std::size_t last = payload.find_last_not_of(json_blanks);
    return first != std::string_view::npos && payload[first] == '{' && payload[last] == '}';
}

std::string ItemPath(std::string_view list, std::size_t index)
{
    return std::string{list} + "[" + std::to_string(index) + "]";
}

// The path of the first field that is missing or of another kind is the failure, so it is returned as text for the
// reason to name; empty when every field was read.
std::string ReadStatus(const config_section::ConfigValue& object, BrokerStatus& out)
{
    std::string missing;
    Fields fields{object, std::string{}, missing};
    fields.Text("endpoint", out.endpoint);
    fields.Whole("started", out.startedMs);
    fields.Whole("now", out.nowMs);

    const config_section::ConfigValue* totals = fields.Find("totals", config_section::ValueKind::Mapping);
    if (totals != nullptr)
    {
        Fields counts{*totals, "totals", missing};
        counts.Whole("forwarded", out.forwarded);
        counts.Whole("notDelivered", out.notDelivered);
        counts.Whole("rejected", out.rejected);
    }

    const config_section::ConfigValue* dealers = fields.Find("dealers", config_section::ValueKind::Sequence);
    for (std::size_t i = 0; dealers != nullptr && missing.empty() && i < dealers->children.size(); ++i)
    {
        Dealer dealer{};
        Fields item{dealers->children[i], ItemPath("dealers", i), missing};
        item.Text("name", dealer.name);
        item.Text("address", dealer.address);
        item.Whole("since", dealer.sinceMs);
        item.Whole("messages", dealer.messages);
        item.Whole("lastMessage", dealer.lastMessageMs);
        out.dealers.push_back(std::move(dealer));
    }

    const config_section::ConfigValue* unnamed = fields.Find("unnamed", config_section::ValueKind::Sequence);
    for (std::size_t i = 0; unnamed != nullptr && missing.empty() && i < unnamed->children.size(); ++i)
    {
        UnnamedConnection connection{};
        Fields item{unnamed->children[i], ItemPath("unnamed", i), missing};
        item.Text("address", connection.address);
        item.Whole("since", connection.sinceMs);
        out.unnamed.push_back(std::move(connection));
    }

    return missing;
}

// As ReadStatus: the path of the field that could not be read, or empty.
std::string ReadEvent(const config_section::ConfigValue& object, BrokerEvent& out)
{
    std::string missing;
    Fields fields{object, std::string{}, missing};
    fields.Whole("time", out.timeMs);
    fields.Text("level", out.level);
    fields.Text("kind", out.kind);
    fields.Text("name", out.name);
    fields.Text("text", out.text);
    return missing;
}

// A pointer, not std::optional: the dealer is read in place.
const Dealer* FindDealer(const BrokerStatus& status, std::string_view name)
{
    const std::vector<Dealer>::const_iterator found = std::ranges::find(status.dealers, name, &Dealer::name);
    return found != status.dealers.end() ? &*found : nullptr;
}

double SecondsBetween(const BrokerStatus& previous, const BrokerStatus& current)
{
    return static_cast<double>(current.nowMs - previous.nowMs) / static_cast<double>(ms_per_second);
}

std::string TwoDigits(std::int64_t value)
{
    return (value < 10 ? "0" : "") + std::to_string(value);
}

} // namespace

ParseCode ParseMessage(std::string_view topic, std::string_view payload, BrokerMessage& out, std::string& reason)
{
    const bool isStatus = topic == status_topic;
    if (!isStatus && topic != event_topic)
    {
        return ParseCode::UnknownTopic;
    }

    config_section::ConfigValue object{};
    std::string error;
    if (config_section::ParseConfigText(payload, object, error) != config_section::LoadCode::Ok)
    {
        reason = std::string{topic} + " is not JSON: " + error;
        return ParseCode::Malformed;
    }

    if (object.kind != config_section::ValueKind::Mapping || !IsBraced(payload))
    {
        reason = std::string{topic} + " is not a JSON object";
        return ParseCode::Malformed;
    }

    std::string versionMissing;
    std::int64_t version = 0;
    Fields{object, std::string{}, versionMissing}.Whole("version", version);
    if (!versionMissing.empty() || version != status_version)
    {
        return ParseCode::OtherVersion;
    }

    BrokerMessage message{};
    message.kind = isStatus ? MessageKind::Status : MessageKind::Event;
    const std::string missing = isStatus ? ReadStatus(object, message.status) : ReadEvent(object, message.event);
    if (!missing.empty())
    {
        reason = std::string{topic} + " misses or mistypes a field: " + missing;
        return ParseCode::Malformed;
    }

    out = std::move(message);
    return ParseCode::Ok;
}

std::vector<DealerRate> MessageRates(const BrokerStatus* previous, const BrokerStatus& current)
{
    const bool usable = previous != nullptr && current.nowMs > previous->nowMs;
    std::vector<DealerRate> rates;
    rates.reserve(current.dealers.size());
    for (const Dealer& dealer : current.dealers)
    {
        DealerRate rate{dealer.name, std::nullopt};
        const Dealer* before = usable ? FindDealer(*previous, dealer.name) : nullptr;
        // A dealer that reconnected counts from 0 again.
        if (before != nullptr && before->sinceMs == dealer.sinceMs && dealer.messages >= before->messages)
        {
            rate.perSecond = static_cast<double>(dealer.messages - before->messages) / SecondsBetween(*previous, current);
        }

        rates.push_back(std::move(rate));
    }

    return rates;
}

std::optional<double> ForwardedRate(const BrokerStatus* previous, const BrokerStatus& current)
{
    if (previous == nullptr || current.nowMs <= previous->nowMs || current.startedMs != previous->startedMs)
    {
        return std::nullopt;
    }

    return (static_cast<double>(current.forwarded) - static_cast<double>(previous->forwarded)) /
           SecondsBetween(*previous, current);
}

std::string FormatAge(std::int64_t ms)
{
    const std::int64_t seconds = std::max<std::int64_t>(0, ms) / ms_per_second;
    if (seconds < seconds_per_minute)
    {
        return std::to_string(seconds) + "s";
    }

    if (seconds < seconds_per_hour)
    {
        return std::to_string(seconds / seconds_per_minute) + "m " + TwoDigits(seconds % seconds_per_minute) + "s";
    }

    if (seconds < seconds_per_day)
    {
        return std::to_string(seconds / seconds_per_hour) + "h " +
               TwoDigits(seconds % seconds_per_hour / seconds_per_minute) + "m";
    }

    return std::to_string(seconds / seconds_per_day) + "d " + TwoDigits(seconds % seconds_per_day / seconds_per_hour) +
           "h";
}

class BrokerFollower::Engine
{
public:
    Engine(std::string endpoint, std::function<void()> changed)
        : endpoint{std::move(endpoint)}
        , changed{std::move(changed)}
    {
    }

    ~Engine()
    {
        Stop();
    }

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // As the web gateway: a follower follows once, and after Stop it stays stopped.
    StartCode Start()
    {
        const std::lock_guard<std::mutex> lock{control};
        if (started)
        {
            return StartCode::AlreadyStarted;
        }

        try
        {
            if (!context.has_value())
            {
                context.emplace();
            }

            zmq::socket_t socket{context.value(), zmq::socket_type::sub};
            socket.set(zmq::sockopt::linger, 0);
            // Events first: the broker reads the subscriptions in order, so once a status comes, the events come too.
            // No conflate, which would lose events.
            socket.set(zmq::sockopt::subscribe, event_topic);
            socket.set(zmq::sockopt::subscribe, status_topic);
            socket.connect(endpoint);

            // Before the thread exists, so a failure of its own is not overwritten.
            {
                const std::lock_guard<std::mutex> stateLock{mutex};
                snapshot.following = true;
            }
            running = true;
            thread = std::thread{[this, socket = std::move(socket)]() mutable { Follow(socket); }};
        }
        catch (const zmq::error_t& error)
        {
            const std::lock_guard<std::mutex> stateLock{mutex};
            snapshot.lastError = "Cannot follow " + endpoint + ": " + error.what();
            return StartCode::BadEndpoint;
        }

        started = true;
        return StartCode::Ok;
    }

    void Stop()
    {
        const std::lock_guard<std::mutex> lock{control};
        if (!running.exchange(false))
        {
            return;
        }

        if (thread.joinable())
        {
            thread.join();
        }

        const std::lock_guard<std::mutex> stateLock{mutex};
        snapshot.following = false;
    }

    Snapshot Latest() const
    {
        const std::lock_guard<std::mutex> lock{mutex};
        return snapshot;
    }

    std::vector<NumberedEvent> EventsAfter(std::uint64_t sequence) const
    {
        const std::lock_guard<std::mutex> lock{mutex};
        const std::deque<NumberedEvent>::const_iterator first =
            std::ranges::upper_bound(events, sequence, {}, &NumberedEvent::sequence);
        return std::vector<NumberedEvent>{first, events.end()};
    }

private:
    // cppzmq throws. A signal that interrupts a wait is waited out; any other error ends the following, and the
    // snapshot says why.
    void Follow(zmq::socket_t& socket)
    {
        while (running)
        {
            try
            {
                zmq::pollitem_t items[] = {{socket.handle(), 0, ZMQ_POLLIN, 0}};
                zmq::poll(items, 1, poll_step);
                if ((items[0].revents & ZMQ_POLLIN) != 0)
                {
                    TakeWaiting(socket);
                }
            }
            catch (const zmq::error_t& error)
            {
                if (error.num() != EINTR)
                {
                    const std::lock_guard<std::mutex> lock{mutex};
                    snapshot.following = false;
                    snapshot.lastError = "Following " + endpoint + " ended: " + error.what();
                    return;
                }
            }
        }
    }

    // Everything queued, so a burst of events is taken at once, and whoever waits is told once after it.
    void TakeWaiting(zmq::socket_t& socket)
    {
        bool took = false;
        while (running)
        {
            std::vector<zmq::message_t> frames;
            if (!zmq::recv_multipart(socket, std::back_inserter(frames), zmq::recv_flags::dontwait).has_value())
            {
                break;
            }

            took = Take(frames) || took;
        }

        // Outside the mutex, so the one told can read at once.
        if (took && changed)
        {
            changed();
        }
    }

    // true when a status or an event was kept, false for a message skipped or malformed.
    bool Take(const std::vector<zmq::message_t>& frames)
    {
        BrokerMessage message{};
        std::string reason;
        ParseCode code = ParseCode::Malformed;
        if (frames.size() == message_frames)
        {
            code = ParseMessage(frames[0].to_string_view(), frames[1].to_string_view(), message, reason);
        }
        else
        {
            reason = "expected 2 frames (topic, JSON), got " + std::to_string(frames.size());
        }

        const std::lock_guard<std::mutex> lock{mutex};
        if (code == ParseCode::Malformed)
        {
            ++snapshot.malformed;
            snapshot.lastError = std::move(reason);
            return false;
        }

        if (code != ParseCode::Ok)
        {
            ++snapshot.skipped;
            return false;
        }

        if (message.kind == MessageKind::Status)
        {
            TakeStatus(std::move(message.status));
        }
        else
        {
            TakeEvent(std::move(message.event));
        }
        return true;
    }

    // Under the mutex.
    void TakeStatus(BrokerStatus status)
    {
        const BrokerStatus* previous = snapshot.status.has_value() ? &snapshot.status.value() : nullptr;
        snapshot.rates = MessageRates(previous, status);
        snapshot.forwardedRate = ForwardedRate(previous, status);
        snapshot.status = std::move(status);
        snapshot.statusAt = Clock::now();
        ++snapshot.statuses;
    }

    // Under the mutex.
    void TakeEvent(BrokerEvent event)
    {
        ++snapshot.lastEvent;
        events.push_back(NumberedEvent{snapshot.lastEvent, std::move(event)});
        if (events.size() > max_events)
        {
            events.pop_front();
        }
    }

    std::string endpoint;
    // Called by the thread only.
    std::function<void()> changed;
    // Made by Start, inside its catch of cppzmq's errors; it outlives the thread, which closes the socket.
    std::optional<zmq::context_t> context;
    // Start and Stop, one at a time.
    std::mutex control;
    bool started = false;
    std::atomic<bool> running{false};
    std::thread thread;
    // Under it: everything read.
    mutable std::mutex mutex;
    Snapshot snapshot;
    std::deque<NumberedEvent> events;
};

BrokerFollower::BrokerFollower(std::string endpoint, std::function<void()> changed)
    : engine{std::make_unique<Engine>(std::move(endpoint), std::move(changed))}
{
}

BrokerFollower::~BrokerFollower() = default;

BrokerFollower::BrokerFollower(BrokerFollower&& other) noexcept = default;

BrokerFollower& BrokerFollower::operator=(BrokerFollower&& other) noexcept = default;

StartCode BrokerFollower::Start()
{
    return engine->Start();
}

void BrokerFollower::Stop()
{
    engine->Stop();
}

Snapshot BrokerFollower::Latest() const
{
    return engine->Latest();
}

std::vector<NumberedEvent> BrokerFollower::EventsAfter(std::uint64_t sequence) const
{
    return engine->EventsAfter(sequence);
}

} // namespace broker_status
