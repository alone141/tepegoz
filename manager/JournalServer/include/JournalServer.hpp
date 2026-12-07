#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace journal_server
{

constexpr std::string_view default_endpoint = "tcp://*:6670";
constexpr std::string_view default_journalctl = "journalctl";
constexpr std::string_view default_systemctl = "systemctl";
constexpr std::string_view default_cgroup_root = "/sys/fs/cgroup";
constexpr std::string_view default_proc_root = "/proc";
constexpr int default_lines = 50;
constexpr int max_lines = 1000;
// A "services" read may take more lines, so a reader that has fallen behind catches up in a few reads.
constexpr int max_services_lines = 10000;
// The most names one "services" read may list.
constexpr std::size_t max_services = 256;
constexpr std::size_t max_name_length = 63;
constexpr std::size_t max_cursor_length = 512;
// More journal output than this is cut at its last whole line.
constexpr std::size_t max_output_bytes = 4 * 1024 * 1024;
// The same for a "services" read: max_services_lines entries of about 1.6 kB each, journalctl's fields included.
constexpr std::size_t max_services_output_bytes = 16 * 1024 * 1024;
constexpr std::chrono::milliseconds command_timeout{5000};
constexpr std::chrono::milliseconds poll_period{200};
// A command line longer than this is cut in a "members" reply.
constexpr std::size_t max_cmdline_bytes = 4096;
// The version a "version" request answers with; it grows when the protocol does. Version 2 added "members", version 3
// the journal read of kind "services".
constexpr int protocol_version = 3;

enum class TargetKind
{
    Manager,
    Service,
    Pid,
    // Several services, and the manager's own cgroup task_pm as "pm", merged into one read.
    Services,
};

// One journal read: whose lines, how many, and from where.
struct JournalRequest
{
    TargetKind kind = TargetKind::Manager;
    // The service's ProcessName, the pid in decimal, or for Services the names separated by commas, such as
    // "alpha,beta,pm"; empty for the manager.
    std::string value;
    int lines = default_lines;
    // Lines after this journal cursor; empty for the newest lines.
    std::string afterCursor;
};

// Where the manager's own journal entries, and those of its services, are found.
struct ManagerIdentity
{
    // The manager's systemd unit, such as tepegoz.service; empty when it runs outside one.
    std::string unit;
    // Matched instead of the unit when there is none.
    int pid = 0;
    // journald's _SYSTEMD_CGROUP of the folder that holds task_pm and every task_<name>, such as
    // /system.slice/tepegoz.service; "/" outside a unit.
    std::string serviceCgroupParent = "/";
};

// Where the server reads cgroups and processes. Tests point these at a folder of their own.
struct SystemPaths
{
    std::filesystem::path cgroupRoot{default_cgroup_root};
    std::filesystem::path procRoot{default_proc_root};
};

// One process in a service's cgroup.
struct CgroupMember
{
    int pid = 0;
    // From /proc/<pid>/comm; empty when the process has gone.
    std::string comm;
    // VmRSS from /proc/<pid>/status; 0 when it has none, as a kernel thread or a process that has gone.
    std::uint64_t rssBytes = 0;
    // The arguments separated by spaces, cut after max_cmdline_bytes.
    std::string cmdline;
};

// A task_<name> cgroup and the processes in it.
struct ServiceCgroup
{
    // The service's ProcessName: the folder's name without task_.
    std::string name;
    std::vector<CgroupMember> members;
};

enum class RequestCode
{
    Ok,
    UnknownRequest,
    UnknownKind,
    BadService,
    EmptyServiceName,
    TooManyServices,
    BadPid,
    BadLines,
    BadCursor,
    NoUnit,
};

enum class StartCode
{
    Ok,
    BindFailed,
};

enum class MembersCode
{
    Ok,
    NoCgroupFolder,
};

/**
 * @brief Work out the manager's identity from the cgroup that holds its services' cgroups.
 * @param serviceCgroupParent journald form of that cgroup, such as /system.slice/tepegoz.service.
 * @param pid The manager's pid.
 * @return The identity. Its unit is the innermost path component that ends in .service, or empty without one.
 */
ManagerIdentity IdentityFromCgroup(std::string_view serviceCgroupParent, int pid);

/**
 * @brief Read the frames of a "journal" request: kind, value, lines and cursor, after the request name.
 * @param frames The request's frames, starting with "journal".
 * @param out Receives the request on success.
 * @return RequestCode::Ok, or what is wrong with the request.
 */
RequestCode ParseJournalRequest(const std::vector<std::string>& frames, JournalRequest& out);

/**
 * @brief Build the journalctl arguments, without the program name, that read @p request.
 * @param request The read, as ParseJournalRequest() returns it.
 * @param manager Where the manager's and its services' entries are.
 * @param out Receives the arguments on success.
 * @return RequestCode::Ok, or what is wrong with the request.
 */
RequestCode BuildJournalArgs(const JournalRequest& request, const ManagerIdentity& manager, std::vector<std::string>& out);

/**
 * @brief Build the systemctl arguments, without the program name, that show the manager's unit status.
 * @param manager The manager's identity.
 * @param out Receives the arguments on success.
 * @return RequestCode::Ok, or NoUnit when the manager runs outside a systemd unit.
 */
RequestCode BuildUnitStatusArgs(const ManagerIdentity& manager, std::vector<std::string>& out);

/**
 * @brief Return the text a client sees for a request that was refused.
 * @param code A failure of ParseJournalRequest(), BuildJournalArgs() or BuildUnitStatusArgs().
 * @return A short English explanation.
 */
std::string Describe(RequestCode code);

/**
 * @brief Read every task_<name> cgroup the manager made for its services, and the processes in each.
 * @param parent The folder that holds task_pm and every task_<name>.
 * @param procRoot Where /proc is mounted.
 * @param out Receives one entry per task_<name> folder, ordered by name, each with its processes ordered by pid.
 *            task_pm, the manager's own, is left out.
 * @return MembersCode::Ok, or NoCgroupFolder when @p parent cannot be listed.
 */
MembersCode ReadServiceCgroups(const std::filesystem::path& parent, const std::filesystem::path& procRoot,
                               std::vector<ServiceCgroup>& out);

/**
 * @brief Write @p cgroups as the payload of a "members" reply.
 * @param cgroups The cgroups, as ReadServiceCgroups() fills them.
 * @return For each cgroup a line "cgroup<TAB>name", then a line "pid<TAB>name<TAB>pid<TAB>rss bytes<TAB>comm<TAB>cmdline"
 *         per process. Control characters in comm and cmdline become spaces.
 */
std::string FormatServiceCgroups(const std::vector<ServiceCgroup>& cgroups);

class JournalServer
{
public:
    /**
     * @brief Keep what the server needs. Start() binds the endpoint and starts answering.
     * @param endpoint ZeroMQ endpoint to bind, normally default_endpoint.
     * @param manager Where the manager's and its services' journal entries are.
     * @param journalctl journalctl to run: a path, or a name looked up on PATH.
     * @param systemctl systemctl to run: a path, or a name looked up on PATH.
     * @param paths Where the cgroups and /proc are, for "members".
     */
    JournalServer(std::string endpoint, ManagerIdentity manager, std::string journalctl, std::string systemctl,
                  SystemPaths paths = {});

    /**
     * @brief Stop answering. A journalctl still running is killed.
     */
    ~JournalServer();

    JournalServer(const JournalServer&) = delete;
    JournalServer& operator=(const JournalServer&) = delete;

    /**
     * @brief Take over the serving thread of @p other.
     * @param other Server to move from. It no longer serves.
     */
    JournalServer(JournalServer&& other) noexcept;

    /**
     * @brief Stop this server and take over the serving thread of @p other.
     * @param other Server to move from. It no longer serves.
     * @return This server.
     */
    JournalServer& operator=(JournalServer&& other) noexcept;

    /**
     * @brief Bind the endpoint and answer requests on a thread of its own.
     * @param error Receives ZeroMQ's message when the bind fails.
     * @return StartCode::Ok, or BindFailed. A server that already serves returns Ok.
     */
    StartCode Start(std::string& error);

    /**
     * @brief Return the endpoint the server is bound to, with a wildcard port resolved.
     * @return The bound endpoint, or empty before a successful Start().
     */
    std::string BoundEndpoint() const;

private:
    struct Shared;

    static void Serve(std::shared_ptr<Shared> shared);
    void Stop();

    std::shared_ptr<Shared> shared;
    std::thread worker;
};

} // namespace journal_server
