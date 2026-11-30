#pragma once

#include "EventStream.hpp"

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

namespace web_gateway
{

// One thing someone did through the page.
struct Action
{
    // 1 for the first action the gateway records, one more for each after it.
    std::uint64_t sequence = 0;
    // Wall-clock ms since the epoch, as the page shows times.
    std::int64_t timeMs = 0;
    // The name the person gave.
    std::string user;
    // Where the request came from.
    std::string address;
    // What was asked, such as "restart flaky".
    std::string what;
    // How it went, such as "accepted by the manager".
    std::string outcome;
};

// Who did what through the page: written to the gateway's output, which systemd keeps in the journal, and the last
// max_actions kept for the page. As a part of the event stream it sends the actions a stream has not had.
class ActionLog : public StreamPart
{
public:
    /**
     * @brief Keep the signal to bump for each action.
     * @param signal Bumped when an action is recorded.
     */
    explicit ActionLog(ChangeSignal& signal);

    /**
     * @brief Record an action, print it, and wake the streams.
     * @param user The name the person gave.
     * @param address Where the request came from.
     * @param what What was asked.
     * @param outcome How it went.
     */
    void Record(const std::string& user, const std::string& address, const std::string& what,
                const std::string& outcome);

    /**
     * @brief Write the kept actions as JSON.
     * @return {"actions": [...]}, oldest first.
     */
    std::string Json() const;

    /**
     * @brief Append an "actions" event with the actions recorded after @p mark.
     * @param mark The sequence of the last action the stream had.
     * @param quiet Not used: the actions are sent as they come.
     * @param out Receives the event, when there is one.
     */
    void AppendNew(std::uint64_t& mark, bool quiet, std::string& out) const override;

private:
    ChangeSignal& signal;
    mutable std::mutex mutex;
    std::deque<Action> actions;
    std::uint64_t sequence = 0;
};

} // namespace web_gateway
