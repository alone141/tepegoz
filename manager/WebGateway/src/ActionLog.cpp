#include "ActionLog.hpp"
#include "ServiceRegistry.hpp"
#include "WebGateway.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>

namespace web_gateway
{

namespace
{

std::string ActionJson(const Action& action)
{
    service_registry::JsonObject object{};
    object.AddNumber("sequence", static_cast<long long>(action.sequence));
    object.AddNumber("timeMs", action.timeMs);
    object.AddText("user", action.user);
    object.AddText("address", action.address);
    object.AddText("what", action.what);
    object.AddText("outcome", action.outcome);
    return object.Text();
}

} // namespace

ActionLog::ActionLog(ChangeSignal& signal)
    : signal{signal}
{
}

void ActionLog::Record(const std::string& user, const std::string& address, const std::string& what,
                       const std::string& outcome)
{
    Action action{};
    action.timeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    action.user = user;
    action.address = address;
    action.what = what;
    action.outcome = outcome;
    {
        // Printed under the lock too, so two actions' lines cannot mix.
        const std::lock_guard<std::mutex> lock{mutex};
        action.sequence = ++sequence;
        std::cout << "Action by " << user << " from " << address << ": " << what << ": " << outcome << std::endl;
        actions.push_back(action);
        while (actions.size() > max_actions)
        {
            actions.pop_front();
        }
    }
    signal.Bump();
}

std::string ActionLog::Json() const
{
    const std::lock_guard<std::mutex> lock{mutex};
    std::string list{"["};
    for (const Action& action : actions)
    {
        list += (list.size() > 1 ? "," : "") + ActionJson(action);
    }
    list += "]";

    service_registry::JsonObject object{};
    object.AddJson("actions", list);
    return object.Text();
}

void ActionLog::AppendNew(std::uint64_t& mark, bool, std::string& out) const
{
    const std::lock_guard<std::mutex> lock{mutex};
    std::string list{};
    for (const Action& action : actions)
    {
        if (action.sequence > mark)
        {
            list += (list.empty() ? "" : ",") + ActionJson(action);
        }
    }

    if (list.empty())
    {
        return;
    }

    out += "event: actions\ndata: [" + list + "]\n\n";
    mark = sequence;
}

} // namespace web_gateway
