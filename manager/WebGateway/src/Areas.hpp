#pragma once

// Each area of the page adds its requests to the server here, from a source file of its own, so areas can be built
// side by side. The engine in WebGateway.cpp owns what they use and calls each once, before the server starts.

namespace web_gateway
{

class ActionLog;
class CommandSender;
class EventStream;
class HttpServer;
class ReportFeed;

/**
 * @brief Serve the page's files, the newest report and the stream of events.
 * @param server The server to add to.
 * @param feed The manager's reports.
 * @param stream The page's stream of events.
 */
void AddStatusArea(HttpServer& server, const ReportFeed& feed, const EventStream& stream);

/**
 * @brief Serve start, stop and restart of a service, each recorded with the name of who asked.
 * @param server The server to add to.
 * @param feed The manager's reports, to know which services there are.
 * @param sender Sends the commands to the manager.
 * @param actions Records each command and its answer.
 */
void AddCommandArea(HttpServer& server, const ReportFeed& feed, const CommandSender& sender, ActionLog& actions);

/**
 * @brief Serve the list of what was done through the page.
 * @param server The server to add to.
 * @param actions The actions recorded.
 */
void AddActivityArea(HttpServer& server, const ActionLog& actions);

} // namespace web_gateway
