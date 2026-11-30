#pragma once

// Each area of the page adds its requests to the server here, from a source file of its own, so areas can be built
// side by side. The engine in WebGateway.cpp owns what they use and calls each once, before the server starts.

namespace journal_client
{
class JournalClient;
} // namespace journal_client

namespace web_gateway
{

class ActionLog;
class CommandSender;
class EventStream;
class HttpServer;
class NetworkFeed;
class LogRecorder;
class ReportFeed;
class ServiceHistory;
struct Settings;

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

/**
 * @brief Serve a service's figures and states over the last history_span, for the graphs of its view, and every
 *        service's at once, for the Usage view.
 * @param server The server to add to.
 * @param history The kept history of each service.
 */
void AddServiceArea(HttpServer& server, const ServiceHistory& history);

/**
 * @brief Serve the logs as the manager's journal server reads them: a journal after the cursor the page has, the
 *        status of the manager's unit, and the processes in each service's cgroup. Nothing is kept per reader.
 * @param server The server to add to.
 * @param journal Asks the manager's journal server.
 */
void AddLogArea(HttpServer& server, const journal_client::JournalClient& journal);

/**
 * @brief Serve the network manager's newest status and the broker's events kept.
 * @param server The server to add to.
 * @param network The broker's status and events.
 */
void AddNetworkArea(HttpServer& server, const NetworkFeed& network);

/**
 * @brief Serve recording logs on the manager's machine: starting and stopping a recording, each recorded with the
 *        name of who asked, the list of recordings, and the download of their files.
 * @param server The server to add to.
 * @param feed The manager's reports, to know which services there are.
 * @param recorder Records the journals into files.
 * @param actions Records each start and stop.
 */
void AddRecordArea(HttpServer& server, const ReportFeed& feed, LogRecorder& recorder, ActionLog& actions);

/**
 * @brief Serve the manager's service registry: what is registered, and adding, replacing, updating and removing
 *        services. Each change is recorded, also a refused one; a dry run is not.
 * @param server The server to add to.
 * @param settings Where the registry is and how long a request waits for its answer.
 * @param actions Records each change and its answer.
 */
void AddRegistryArea(HttpServer& server, const Settings& settings, ActionLog& actions);

} // namespace web_gateway
