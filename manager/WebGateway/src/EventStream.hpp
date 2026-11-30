#pragma once

#include "HttpServer.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace web_gateway
{

// Wakes the event streams when something they send has changed.
class ChangeSignal
{
public:
    /**
     * @brief Tell every waiting stream that something changed.
     */
    void Bump();

    /**
     * @brief End every wait, now and later. A closed signal stays closed.
     */
    void Close();

    /**
     * @brief Tell whether Close was called.
     * @return true once closed.
     */
    bool Closed() const;

    /**
     * @brief Return how many changes there have been.
     * @return The count, which only grows.
     */
    std::uint64_t Count() const;

    /**
     * @brief Wait until the count is past @p seen, the signal closes, or @p timeout passes.
     * @param seen The count the caller has seen.
     * @param timeout The longest wait.
     * @return The count when the wait ended. It equals @p seen when the time ran out with no change.
     */
    std::uint64_t WaitPast(std::uint64_t seen, std::chrono::milliseconds timeout);

private:
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::uint64_t count = 0;
    bool closed = false;
};

// One kind of event that the page's stream sends.
class StreamPart
{
public:
    virtual ~StreamPart() = default;

    /**
     * @brief Append the events of this part that a stream has not had yet.
     * @param mark This part's record of what the stream has had: 0 when it opens, then whatever the part keeps there.
     * @param quiet Nothing changed for a whole quiet_period, or the stream has just opened: a part that tells its
     *        state also when it is unchanged does so now.
     * @param out Receives the events, each ending in a blank line.
     */
    virtual void AppendNew(std::uint64_t& mark, bool quiet, std::string& out) const = 0;
};

// The stream of server-sent events that the page opens: the events of each part, as they change.
class EventStream
{
public:
    /**
     * @brief Keep the signal and the parts. Both must outlive every stream.
     * @param signal Bumped by the parts when they change.
     * @param parts The kinds of event a stream sends, in that order.
     */
    EventStream(ChangeSignal& signal, std::vector<const StreamPart*> parts);

    /**
     * @brief Make the writer of one new stream.
     * @return A writer that sends the retry time and each part's state first, then what changes, and ends once the
     *         signal closes.
     */
    StreamWriter Open() const;

private:
    ChangeSignal& signal;
    std::vector<const StreamPart*> parts;
};

} // namespace web_gateway
