#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <string_view>

namespace web_gateway
{

// The commands the page sends about one service.
enum class ServiceCommand
{
    Start,
    Stop,
    Restart,
};

enum class CommandAnswer
{
    Accepted,
    Refused,
    NoAnswer,
    NotSent,
};

// Sends the page's commands to the manager's broker as Göz does: with the identity GUI, which the manager answers
// with accepted or refused, on a new connection for each command. Safe to use from several threads at once.
class CommandSender
{
public:
    /**
     * @brief Keep where the broker is and how long a command waits. Nothing is connected yet.
     * @param endpoint The manager's broker.
     * @param timeout How long a command waits for its answer.
     */
    CommandSender(std::string endpoint, std::chrono::milliseconds timeout);

    ~CommandSender();

    CommandSender(const CommandSender&) = delete;
    CommandSender& operator=(const CommandSender&) = delete;

    /**
     * @brief Send a command for one service and wait for the manager's answer.
     * @param command The command.
     * @param service The service's ProcessName, at most 31 bytes.
     * @return CommandAnswer::Accepted or Refused as the manager answered; NoAnswer when none came in time; NotSent
     *         when the broker cannot be reached or the name does not fit.
     */
    CommandAnswer Send(ServiceCommand command, std::string_view service) const;

private:
    struct Context;

    std::string endpoint;
    std::chrono::milliseconds timeout;
    std::unique_ptr<Context> context;
};

} // namespace web_gateway
