#include "CommandSender.hpp"
#include "TepegozCommands.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <zmq.hpp>
#include <zmq_addon.hpp>

namespace web_gateway
{

namespace
{

using Clock = std::chrono::steady_clock;

constexpr std::chrono::milliseconds poll_step{100};
constexpr int send_timeout_ms = 500;
constexpr std::string_view accepted_answer = "1";
constexpr std::string_view refused_answer = "0";

tepegoz::CommandCode WireCommand(ServiceCommand command)
{
    switch (command)
    {
    case ServiceCommand::Start:
        return tepegoz::CommandCode::StartService;
    case ServiceCommand::Stop:
        return tepegoz::CommandCode::StopService;
    case ServiceCommand::Restart:
        return tepegoz::CommandCode::RestartService;
    }
    return tepegoz::CommandCode::Unknown;
}

} // namespace

struct CommandSender::Context
{
    zmq::context_t zmqContext;
};

CommandSender::CommandSender(std::string endpoint, std::chrono::milliseconds timeout)
    : endpoint{std::move(endpoint)}
    , timeout{timeout}
    , context{std::make_unique<Context>()}
{
}

CommandSender::~CommandSender() = default;

// cppzmq throws; any error of the socket means the command did not reach the manager, or its answer did not come.
CommandAnswer CommandSender::Send(ServiceCommand command, std::string_view service) const
{
    tepegoz::CommandMessage message{};
    if (service.empty() || service.size() >= sizeof(message.serviceName))
    {
        return CommandAnswer::NotSent;
    }

    message.command = WireCommand(command);
    std::memcpy(message.serviceName, service.data(), service.size());

    // One at a time: a second connection under the identity would take it over, and with it the first's answer.
    const std::lock_guard<std::mutex> lock{sending};
    bool sent = false;
    try
    {
        // A new connection for each command takes the identity over from any connection that holds it, as Göz does,
        // so an answer cannot go to a connection a firewall dropped without a word.
        zmq::socket_t socket{context->zmqContext, zmq::socket_type::dealer};
        socket.set(zmq::sockopt::routing_id, tepegoz::comm::web_id);
        // Refuse the send while the broker cannot be reached, instead of queueing it for whenever it comes back.
        socket.set(zmq::sockopt::immediate, 1);
        socket.set(zmq::sockopt::sndtimeo, send_timeout_ms);
        socket.set(zmq::sockopt::linger, 0);
        socket.connect(endpoint);
        const std::string& destination = tepegoz::comm::tepegoz_id;
        sent = socket.send(zmq::buffer(destination), zmq::send_flags::sndmore).has_value() &&
               socket.send(zmq::buffer(&message, sizeof(message)), zmq::send_flags::none).has_value();
        if (!sent)
        {
            return CommandAnswer::NotSent;
        }

        const Clock::time_point deadline = Clock::now() + timeout;
        while (Clock::now() < deadline)
        {
            const std::chrono::milliseconds left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            zmq::pollitem_t items[] = {{socket.handle(), 0, ZMQ_POLLIN, 0}};
            zmq::poll(items, 1, std::max(std::chrono::milliseconds{1}, std::min(left, poll_step)));
            if ((items[0].revents & ZMQ_POLLIN) == 0)
            {
                continue;
            }

            std::vector<zmq::message_t> frames{};
            if (!zmq::recv_multipart(socket, std::back_inserter(frames), zmq::recv_flags::dontwait).has_value() ||
                frames.empty())
            {
                continue;
            }

            // Anything else, such as a version report, is not the answer to this command.
            const std::string answer = frames.back().to_string();
            if (answer == accepted_answer)
            {
                return CommandAnswer::Accepted;
            }
            if (answer == refused_answer)
            {
                return CommandAnswer::Refused;
            }
        }
    }
    catch (const zmq::error_t&)
    {
        return sent ? CommandAnswer::NoAnswer : CommandAnswer::NotSent;
    }

    return CommandAnswer::NoAnswer;
}

} // namespace web_gateway
