#include "NetworkFeed.hpp"
#include "ServiceRegistry.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace web_gateway
{

namespace
{

using Clock = std::chrono::steady_clock;

constexpr std::string_view null_json = "null";

std::string OneDecimal(double value)
{
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "%.1f", value);
    return std::string{buffer};
}

std::string RateOrNull(const std::optional<double>& rate)
{
    return rate.has_value() ? OneDecimal(rate.value()) : std::string{null_json};
}

// How long before @p nowMs a moment was, as FormatAge writes it; null when the moment is unknown (0).
std::string AgeOrNull(std::int64_t nowMs, std::int64_t thenMs, std::string_view after = {})
{
    if (thenMs == 0)
    {
        return std::string{null_json};
    }

    return service_registry::JsonString(broker_status::FormatAge(nowMs - thenMs) + std::string{after});
}

std::string DealerJson(const broker_status::Dealer& dealer, const std::optional<double>& rate, std::int64_t nowMs)
{
    service_registry::JsonObject text{};
    text.AddJson("connectedFor", AgeOrNull(nowMs, dealer.sinceMs));
    text.AddJson("lastMessage", AgeOrNull(nowMs, dealer.lastMessageMs, " ago"));

    service_registry::JsonObject object{};
    object.AddText("name", dealer.name);
    object.AddText("address", dealer.address);
    object.AddNumber("sinceMs", dealer.sinceMs);
    object.AddJson("messages", std::to_string(dealer.messages));
    object.AddNumber("lastMessageMs", dealer.lastMessageMs);
    object.AddJson("perSecond", RateOrNull(rate));
    object.AddJson("text", text.Text());
    return object.Text();
}

std::string UnnamedJson(const broker_status::UnnamedConnection& connection, std::int64_t nowMs)
{
    service_registry::JsonObject text{};
    text.AddJson("connectedFor", AgeOrNull(nowMs, connection.sinceMs));

    service_registry::JsonObject object{};
    object.AddText("address", connection.address);
    object.AddNumber("sinceMs", connection.sinceMs);
    object.AddJson("text", text.Text());
    return object.Text();
}

// The rates are in the order of the status's dealers, as the follower works them out.
std::string StatusJson(const broker_status::BrokerStatus& status, const std::vector<broker_status::DealerRate>& rates,
                       const std::optional<double>& forwardedRate)
{
    service_registry::JsonObject totals{};
    totals.AddJson("forwarded", std::to_string(status.forwarded));
    totals.AddJson("notDelivered", std::to_string(status.notDelivered));
    totals.AddJson("rejected", std::to_string(status.rejected));

    std::string dealers{"["};
    for (std::size_t i = 0; i < status.dealers.size(); ++i)
    {
        const std::optional<double> rate = i < rates.size() ? rates[i].perSecond : std::nullopt;
        dealers += (i > 0 ? "," : "") + DealerJson(status.dealers[i], rate, status.nowMs);
    }
    dealers += "]";

    std::string unnamed{"["};
    for (const broker_status::UnnamedConnection& connection : status.unnamed)
    {
        unnamed += (unnamed.size() > 1 ? "," : "") + UnnamedJson(connection, status.nowMs);
    }
    unnamed += "]";

    service_registry::JsonObject text{};
    text.AddJson("upFor", AgeOrNull(status.nowMs, status.startedMs));

    service_registry::JsonObject object{};
    object.AddText("endpoint", status.endpoint);
    object.AddNumber("startedMs", status.startedMs);
    object.AddNumber("nowMs", status.nowMs);
    object.AddJson("totals", totals.Text());
    object.AddJson("forwardedPerSecond", RateOrNull(forwardedRate));
    object.AddJson("dealers", dealers);
    object.AddJson("unnamed", unnamed);
    object.AddJson("text", text.Text());
    return object.Text();
}

// Whether the follower follows, why not, and the newest status with how long ago it came on this machine's clock.
void AddSnapshot(service_registry::JsonObject& object, const broker_status::Snapshot& snapshot)
{
    const bool hasStatus = snapshot.status.has_value();
    const std::chrono::milliseconds age = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - snapshot.statusAt);
    object.AddFlag("following", snapshot.following);
    object.AddText("lastError", snapshot.lastError);
    object.AddJson("ageMs", hasStatus ? std::to_string(age.count()) : std::string{null_json});
    object.AddJson("status", hasStatus ? StatusJson(snapshot.status.value(), snapshot.rates, snapshot.forwardedRate)
                                       : std::string{null_json});
}

std::string EventsJson(const std::vector<broker_status::NumberedEvent>& events)
{
    std::string list{"["};
    for (const broker_status::NumberedEvent& numbered : events)
    {
        service_registry::JsonObject object{};
        object.AddJson("sequence", std::to_string(numbered.sequence));
        object.AddNumber("timeMs", numbered.event.timeMs);
        object.AddText("level", numbered.event.level);
        object.AddText("kind", numbered.event.kind);
        object.AddText("name", numbered.event.name);
        object.AddText("text", numbered.event.text);
        list += (list.size() > 1 ? "," : "") + object.Text();
    }
    list += "]";
    return list;
}

} // namespace

NetworkStatusPart::NetworkStatusPart(const broker_status::BrokerFollower& follower)
    : follower{follower}
{
}

void NetworkStatusPart::AppendNew(std::uint64_t& mark, bool, std::string& out) const
{
    const broker_status::Snapshot snapshot = follower.Latest();
    if (snapshot.statuses == mark)
    {
        return;
    }

    service_registry::JsonObject object{};
    AddSnapshot(object, snapshot);
    out += "event: network\ndata: " + object.Text() + "\n\n";
    mark = snapshot.statuses;
}

BrokerEventPart::BrokerEventPart(const broker_status::BrokerFollower& follower)
    : follower{follower}
{
}

void BrokerEventPart::AppendNew(std::uint64_t& mark, bool, std::string& out) const
{
    const std::vector<broker_status::NumberedEvent> events = follower.EventsAfter(mark);
    if (events.empty())
    {
        return;
    }

    out += "event: brokerEvents\ndata: " + EventsJson(events) + "\n\n";
    mark = events.back().sequence;
}

NetworkFeed::NetworkFeed(std::string endpoint, ChangeSignal& signal)
    : follower{std::move(endpoint), [&signal] { signal.Bump(); }}
    , statusPart{follower}
    , eventPart{follower}
{
}

void NetworkFeed::Start()
{
    if (follower.Start() == broker_status::StartCode::BadEndpoint)
    {
        std::cerr << follower.Latest().lastError << std::endl;
    }
}

void NetworkFeed::Stop()
{
    follower.Stop();
}

std::string NetworkFeed::Json() const
{
    service_registry::JsonObject object{};
    AddSnapshot(object, follower.Latest());
    object.AddJson("events", EventsJson(follower.EventsAfter(0)));
    return object.Text();
}

const StreamPart& NetworkFeed::StatusPart() const
{
    return statusPart;
}

const StreamPart& NetworkFeed::EventPart() const
{
    return eventPart;
}

} // namespace web_gateway
