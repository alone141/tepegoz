#include "EventStream.hpp"
#include "WebGateway.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace web_gateway
{

namespace
{

// How long a browser waits before it opens a lost stream again, in ms.
constexpr std::string_view stream_retry = "retry: 2000\n";

} // namespace

void ChangeSignal::Bump()
{
    {
        const std::lock_guard<std::mutex> lock{mutex};
        ++count;
    }
    changed.notify_all();
}

void ChangeSignal::Close()
{
    {
        const std::lock_guard<std::mutex> lock{mutex};
        closed = true;
    }
    changed.notify_all();
}

bool ChangeSignal::Closed() const
{
    const std::lock_guard<std::mutex> lock{mutex};
    return closed;
}

std::uint64_t ChangeSignal::Count() const
{
    const std::lock_guard<std::mutex> lock{mutex};
    return count;
}

std::uint64_t ChangeSignal::WaitPast(std::uint64_t seen, std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lock{mutex};
    changed.wait_for(lock, timeout, [this, seen] { return closed || count != seen; });
    return count;
}

EventStream::EventStream(ChangeSignal& signal, std::vector<const StreamPart*> parts)
    : signal{signal}
    , parts{std::move(parts)}
{
}

StreamWriter EventStream::Open() const
{
    // The writer is copied with the library's provider, so what it remembers lives here, shared by the copies.
    struct State
    {
        std::vector<std::uint64_t> marks;
        bool begun = false;
    };

    const std::shared_ptr<State> state = std::make_shared<State>();
    state->marks.assign(parts.size(), 0);
    ChangeSignal* const changes = &signal;
    const std::vector<const StreamPart*> kinds = parts;
    return [state, changes, kinds](std::string& out)
    {
        bool quiet = !state->begun;
        if (!state->begun)
        {
            out.append(stream_retry);
            state->begun = true;
        }

        while (true)
        {
            // Read before the parts are asked, so a change while they are cannot be missed by the wait.
            const std::uint64_t before = changes->Count();
            if (changes->Closed())
            {
                return false;
            }

            for (std::size_t i = 0; i < kinds.size(); ++i)
            {
                kinds[i]->AppendNew(state->marks[i], quiet, out);
            }

            if (!out.empty())
            {
                return true;
            }

            quiet = changes->WaitPast(before, quiet_period) == before;
        }
    };
}

} // namespace web_gateway
