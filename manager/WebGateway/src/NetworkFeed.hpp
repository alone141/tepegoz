#pragma once

#include "BrokerStatus.hpp"
#include "EventStream.hpp"

#include <cstdint>
#include <string>

namespace web_gateway
{

// The network manager's newest status as a part of the event stream: a "network" event each time a new one has
// come, and on opening when one has.
class NetworkStatusPart : public StreamPart
{
public:
    /**
     * @brief Keep the follower to read.
     * @param follower Follows the broker. It must outlive this part.
     */
    explicit NetworkStatusPart(const broker_status::BrokerFollower& follower);

    /**
     * @brief Append a "network" event when a status has come that the stream has not had.
     * @param mark The number of statuses the follower had taken when the stream last had one.
     * @param quiet Not used: a status the stream has had is not sent again.
     * @param out Receives the event, when there is one.
     */
    void AppendNew(std::uint64_t& mark, bool quiet, std::string& out) const override;

private:
    const broker_status::BrokerFollower& follower;
};

// The broker's events as a part of the event stream: a "brokerEvents" event with those a stream has not had.
class BrokerEventPart : public StreamPart
{
public:
    /**
     * @brief Keep the follower to read.
     * @param follower Follows the broker. It must outlive this part.
     */
    explicit BrokerEventPart(const broker_status::BrokerFollower& follower);

    /**
     * @brief Append a "brokerEvents" event with the events kept after @p mark, oldest first.
     * @param mark The sequence of the last event the stream had.
     * @param quiet Not used: the events are sent as they come.
     * @param out Receives the event, when there is one.
     */
    void AppendNew(std::uint64_t& mark, bool quiet, std::string& out) const override;

private:
    const broker_status::BrokerFollower& follower;
};

// Follows the network manager's status and events on a thread of its own, and wakes the event streams for each
// that comes. Its two parts send them on the stream.
class NetworkFeed
{
public:
    /**
     * @brief Keep where the broker publishes. Nothing is opened before Start.
     * @param endpoint The broker's status publisher.
     * @param signal Bumped once the follower has taken new statuses or events.
     */
    NetworkFeed(std::string endpoint, ChangeSignal& signal);

    // The parts refer to the follower, so the feed stays where it was made.
    NetworkFeed(const NetworkFeed&) = delete;
    NetworkFeed& operator=(const NetworkFeed&) = delete;

    // An endpoint ZeroMQ refuses is printed, and Json says so; the gateway serves on without the network.
    /**
     * @brief Begin following the broker. Does nothing when it has begun before.
     */
    void Start();

    /**
     * @brief Stop following and wait for the thread. What was read stays.
     */
    void Stop();

    /**
     * @brief Write what the follower has as the page's JSON.
     * @return The newest status, how long ago it came, whether the follower follows, and the events kept.
     */
    std::string Json() const;

    /**
     * @brief Return the part that sends the newest status.
     * @return The part, which lives as long as the feed.
     */
    const StreamPart& StatusPart() const;

    /**
     * @brief Return the part that sends the broker's events.
     * @return The part, which lives as long as the feed.
     */
    const StreamPart& EventPart() const;

private:
    broker_status::BrokerFollower follower;
    NetworkStatusPart statusPart;
    BrokerEventPart eventPart;
};

} // namespace web_gateway
