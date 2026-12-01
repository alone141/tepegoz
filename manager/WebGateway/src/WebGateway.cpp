#include "WebGateway.hpp"
#include "ActionLog.hpp"
#include "Areas.hpp"
#include "CommandSender.hpp"
#include "EventStream.hpp"
#include "HttpServer.hpp"
#include "JournalClient.hpp"
#include "NetworkFeed.hpp"
#include "LogRecorder.hpp"
#include "ReportFeed.hpp"
#include "ServiceHistory.hpp"
#include "ServiceRegistry.hpp"
#include "StatusTable.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ifaddrs.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <optional>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace web_gateway
{

namespace
{

constexpr std::size_t max_port_digits = 5;
constexpr int max_port = 65535;
constexpr std::string_view origin_scheme = "http://";
constexpr std::string_view null_json = "null";
constexpr std::int64_t nanoseconds_per_millisecond = 1000000;
constexpr unsigned char first_c1_control = 0x80;
constexpr unsigned char last_c1_control = 0x9f;
constexpr unsigned char c1_lead_byte = 0xc2;
constexpr unsigned char delete_character = 0x7f;
// 127.0.0.0/8.
constexpr std::uint32_t loopback_network = 127;
constexpr std::chrono::milliseconds reverse_lookup_wait{3000};

std::string MachineName()
{
    char name[256]{};
    if (::gethostname(name, sizeof(name) - 1) != 0)
    {
        return "localhost";
    }

    return std::string{name};
}

std::string OneDecimal(double value)
{
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "%.1f", value);
    return std::string{buffer};
}

std::string TextOrNull(const std::optional<std::string>& text)
{
    return text.has_value() ? service_registry::JsonString(text.value()) : std::string{null_json};
}

bool EqualsWithoutCase(std::string_view left, std::string_view right)
{
    return std::equal(left.begin(), left.end(), right.begin(), right.end(), [](unsigned char a, unsigned char b)
        {
            return std::tolower(a) == std::tolower(b);
        });
}

bool IsWildcard(std::string_view address)
{
    return address.empty() || address == "0.0.0.0" || address == "::";
}

bool IsLoopback(std::string_view address)
{
    return address == "127.0.0.1" || address == "::1" || EqualsWithoutCase(address, "localhost");
}

// As a Host header names it: an IPv6 address in brackets.
std::string AsHostName(std::string_view name)
{
    if (name.find(':') != std::string_view::npos && !name.starts_with("["))
    {
        return "[" + std::string{name} + "]";
    }

    return std::string{name};
}

bool IsPortNumber(std::string_view text)
{
    if (text.empty() || text.size() > max_port_digits)
    {
        return false;
    }

    int value = 0;
    for (const char digit : text)
    {
        if (digit < '0' || digit > '9')
        {
            return false;
        }
        value = value * 10 + (digit - '0');
    }
    return value <= max_port;
}

// The name in a Host header, with an IPv6 address in its brackets and without the port; empty when the value is
// malformed.
std::string_view HostNameOf(std::string_view host)
{
    std::size_t nameEnd = host.find(':');
    if (host.starts_with("["))
    {
        const std::size_t close = host.find(']');
        if (close == std::string_view::npos)
        {
            return {};
        }

        nameEnd = close + 1 == host.size() ? std::string_view::npos : close + 1;
        if (nameEnd != std::string_view::npos && host[nameEnd] != ':')
        {
            return {};
        }
    }

    if (nameEnd == std::string_view::npos)
    {
        return host;
    }

    if (!IsPortNumber(host.substr(nameEnd + 1)))
    {
        return {};
    }

    return host.substr(0, nameEnd);
}

void AddName(std::vector<std::string>& names, std::string_view name)
{
    if (name.empty())
    {
        return;
    }

    const std::string asHost = AsHostName(name);
    const bool known = std::any_of(names.begin(), names.end(),
                                   [&asHost](const std::string& existing) { return EqualsWithoutCase(existing, asHost); });
    if (!known)
    {
        names.push_back(asHost);
    }
}

// Whether other machines can reach the address, so that DNS may have a name for it: not loopback, not link-local.
bool IsReachable(const sockaddr* address)
{
    if (address->sa_family == AF_INET)
    {
        const std::uint32_t ip = ntohl(reinterpret_cast<const sockaddr_in*>(address)->sin_addr.s_addr);
        return (ip >> 24) != loopback_network;
    }

    const in6_addr& ip = reinterpret_cast<const sockaddr_in6*>(address)->sin6_addr;
    return !IN6_IS_ADDR_LOOPBACK(&ip) && !IN6_IS_ADDR_LINKLOCAL(&ip);
}

// Adds each interface's address to names, and keeps in reachable the ones other machines can reach.
void AddInterfaceAddresses(std::vector<std::string>& names, std::vector<sockaddr_storage>& reachable)
{
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0)
    {
        return;
    }

    for (const ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next)
    {
        if (entry->ifa_addr == nullptr)
        {
            continue;
        }

        char text[INET6_ADDRSTRLEN]{};
        const int family = entry->ifa_addr->sa_family;
        const void* address = nullptr;
        std::size_t size = 0;
        if (family == AF_INET)
        {
            address = &reinterpret_cast<const sockaddr_in*>(entry->ifa_addr)->sin_addr;
            size = sizeof(sockaddr_in);
        }
        else if (family == AF_INET6)
        {
            address = &reinterpret_cast<const sockaddr_in6*>(entry->ifa_addr)->sin6_addr;
            size = sizeof(sockaddr_in6);
        }

        if (address != nullptr && ::inet_ntop(family, address, text, sizeof(text)) != nullptr)
        {
            AddName(names, text);
            if (IsReachable(entry->ifa_addr))
            {
                sockaddr_storage kept{};
                std::memcpy(&kept, entry->ifa_addr, size);
                reachable.push_back(kept);
            }
        }
    }
    ::freeifaddrs(list);
}

// The names the network's DNS gives these addresses (reverse lookups), such as the machine's full name, which a
// browser on another machine may use. Safe to accept: only the network's DNS decides them, where a forward lookup of
// the name a request brings would let a hostile site point its own name here. The lookups run on a thread of their
// own and are waited for at most reverse_lookup_wait, so a DNS server that does not answer cannot hold the page
// back; a name found later is not used.
std::vector<std::string> ReverseNames(std::vector<sockaddr_storage> addresses)
{
    struct Lookups
    {
        std::mutex mutex;
        std::condition_variable finished;
        std::vector<std::string> names;
        bool done = false;
    };

    const std::shared_ptr<Lookups> lookups = std::make_shared<Lookups>();
    std::thread{[lookups, addresses = std::move(addresses)]
        {
            for (const sockaddr_storage& address : addresses)
            {
                char host[NI_MAXHOST]{};
                const socklen_t size = address.ss_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
                if (::getnameinfo(reinterpret_cast<const sockaddr*>(&address), size, host, sizeof(host), nullptr, 0,
                                  NI_NAMEREQD) == 0)
                {
                    const std::lock_guard<std::mutex> lock{lookups->mutex};
                    lookups->names.emplace_back(host);
                }
            }

            {
                const std::lock_guard<std::mutex> lock{lookups->mutex};
                lookups->done = true;
            }
            lookups->finished.notify_all();
        }}.detach();

    std::unique_lock<std::mutex> lock{lookups->mutex};
    lookups->finished.wait_for(lock, reverse_lookup_wait, [&lookups] { return lookups->done; });
    return lookups->names;
}

int HexValue(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }

    const char lower = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower >= 'a' && lower <= 'f')
    {
        return lower - 'a' + 10;
    }

    return -1;
}

// Undoes encodeURIComponent; std::nullopt for a '%' without two hex digits.
std::optional<std::string> PercentDecoded(std::string_view text)
{
    std::string out{};
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] != '%')
        {
            out.push_back(text[i]);
            continue;
        }

        if (i + 2 >= text.size())
        {
            return std::nullopt;
        }

        const int high = HexValue(text[i + 1]);
        const int low = HexValue(text[i + 2]);
        if (high < 0 || low < 0)
        {
            return std::nullopt;
        }

        out.push_back(static_cast<char>(high * 16 + low));
        i += 2;
    }
    return out;
}

bool IsValidUtf8(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size())
    {
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        std::size_t length = 0;
        std::uint32_t point = 0;
        if (lead < 0x80)
        {
            length = 1;
            point = lead;
        }
        else if ((lead & 0xe0) == 0xc0)
        {
            length = 2;
            point = lead & 0x1f;
        }
        else if ((lead & 0xf0) == 0xe0)
        {
            length = 3;
            point = lead & 0x0f;
        }
        else if ((lead & 0xf8) == 0xf0)
        {
            length = 4;
            point = lead & 0x07;
        }
        else
        {
            return false;
        }

        if (i + length > text.size())
        {
            return false;
        }

        for (std::size_t k = 1; k < length; ++k)
        {
            const unsigned char next = static_cast<unsigned char>(text[i + k]);
            if ((next & 0xc0) != 0x80)
            {
                return false;
            }
            point = (point << 6) | (next & 0x3f);
        }

        const std::uint32_t smallest[] = {0, 0, 0x80, 0x800, 0x10000};
        const bool overlong = point < smallest[length];
        const bool surrogate = point >= 0xd800 && point <= 0xdfff;
        if (overlong || surrogate || point > 0x10ffff)
        {
            return false;
        }
        i += length;
    }
    return true;
}

bool HasControlCharacter(std::string_view text)
{
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x20 || c == delete_character)
        {
            return true;
        }

        // U+0080 to U+009F, which UTF-8 writes as C2 80 to C2 9F.
        const unsigned char next = i + 1 < text.size() ? static_cast<unsigned char>(text[i + 1]) : 0;
        if (c == c1_lead_byte && next >= first_c1_control && next <= last_c1_control)
        {
            return true;
        }
    }
    return false;
}

std::string_view Trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
    {
        text.remove_suffix(1);
    }
    return text;
}

// One service, with its figures for graphs and the texts of its cells in the status table: null where none.
std::string ServiceJson(const status_table::StatusTable& table, const status_table::ServiceSample& sample)
{
    const status_table::RowCells cells = table.Cells(sample);
    const bool alive = status_table::IsAlive(sample.state) && sample.pid > 0;
    const bool sampled = alive && sample.gpuState == status_table::GpuState::Sampled;
    const std::optional<double> cpu = alive ? table.CpuPercent(sample.name) : std::nullopt;
    const std::string null{null_json};

    service_registry::JsonObject text{};
    text.AddJson("pid", TextOrNull(cells.pid));
    text.AddJson("uptime", TextOrNull(cells.uptime));
    text.AddJson("cpu", TextOrNull(cells.cpuPercent));
    text.AddJson("memory", TextOrNull(cells.memory));
    text.AddJson("gpu", TextOrNull(cells.gpuPercent));
    text.AddJson("vram", TextOrNull(cells.vram));
    text.AddJson("heartbeat", TextOrNull(cells.heartbeat));

    service_registry::JsonObject object{};
    object.AddText("name", sample.name);
    object.AddText("state", status_table::StateName(sample.state));
    object.AddFlag("alive", alive);
    object.AddFlag("restartToApply", sample.restartToApply);
    object.AddNumber("restarts", sample.restarts);
    object.AddNumber("missedBeats", sample.missedBeats);
    object.AddJson("pid", alive ? std::to_string(sample.pid) : null);
    object.AddJson("cpuPercent", cpu.has_value() ? OneDecimal(cpu.value()) : null);
    object.AddJson("memoryBytes", alive ? std::to_string(sample.memoryBytes) : null);
    object.AddJson("gpuPercent", sampled && sample.gpuPercent >= 0 ? std::to_string(sample.gpuPercent) : null);
    object.AddJson("vramBytes", sampled ? std::to_string(sample.vramBytes) : null);
    object.AddNumber("snapshotMs", sample.snapshotNs / nanoseconds_per_millisecond);
    object.AddJson("text", text.Text());
    return object.Text();
}

} // namespace

std::string ServicesJson(const status_table::StatusTable& table, std::string_view machine)
{
    std::string services{"["};
    for (const status_table::ServiceSample& sample : table.Report())
    {
        services += (services.size() > 1 ? "," : "") + ServiceJson(table, sample);
    }
    services += "]";

    service_registry::JsonObject object{};
    object.AddText("machine", machine);
    object.AddJson("services", services);
    return object.Text();
}

std::vector<std::string> HostNames(std::string_view listenAddress, const std::vector<std::string>& extra)
{
    std::vector<std::string> names{"localhost", "127.0.0.1", "[::1]"};
    if (IsWildcard(listenAddress))
    {
        AddName(names, MachineName());
        std::vector<sockaddr_storage> reachable{};
        AddInterfaceAddresses(names, reachable);
        for (const std::string& name : ReverseNames(std::move(reachable)))
        {
            AddName(names, name);
        }
    }
    else
    {
        AddName(names, listenAddress);
    }

    for (const std::string& name : extra)
    {
        AddName(names, name);
    }
    return names;
}

bool IsOwnHost(std::string_view host, const std::vector<std::string>& names)
{
    const std::string_view name = HostNameOf(host);
    if (name.empty())
    {
        return false;
    }

    return std::any_of(names.begin(), names.end(),
                       [name](const std::string& known) { return EqualsWithoutCase(name, known); });
}

bool IsOwnOrigin(std::string_view origin, std::string_view host)
{
    if (host.empty())
    {
        return false;
    }

    return EqualsWithoutCase(origin, std::string{origin_scheme} + std::string{host});
}

UserCode ReadUser(std::string_view header, std::string& out)
{
    const std::optional<std::string> decoded = PercentDecoded(header);
    if (!decoded.has_value())
    {
        return UserCode::Malformed;
    }

    const std::string_view name = Trimmed(decoded.value());
    if (name.empty())
    {
        return UserCode::Missing;
    }

    if (name.size() > max_user_bytes)
    {
        return UserCode::TooLong;
    }

    if (!IsValidUtf8(name) || HasControlCharacter(name))
    {
        return UserCode::Malformed;
    }

    out = std::string{name};
    return UserCode::Ok;
}

class WebGateway::Engine
{
public:
    explicit Engine(Settings settings)
        : settings{std::move(settings)}
        , feed{this->settings.reports, MachineName(), signal}
        , actions{signal}
        , sender{this->settings.commands, this->settings.commandTimeout}
        , journal{this->settings.journal, this->settings.journalTimeout}
        , network{this->settings.broker, signal}
        , recorder{RecorderSettings{.folder = this->settings.recordsFolder, .journal = this->settings.journal}, signal}
        , stream{signal, std::vector<const StreamPart*>{&feed, &actions, &network.StatusPart(), &network.EventPart(),
                                                         &recorder}}
        , http{ServerSettings{this->settings.listenAddress, this->settings.port,
                              HostNames(this->settings.listenAddress, this->settings.extraHostNames),
                              static_cast<std::size_t>(max_streams)}}
    {
        AddStatusArea(http, feed, stream);
        AddCommandArea(http, feed, sender, actions);
        AddActivityArea(http, actions);
        feed.Listen([this](const status_table::StatusTable& table)
            {
                history.Add(table, std::chrono::steady_clock::now());
            });
        AddServiceArea(http, history);
        AddLogArea(http, journal);
        AddNetworkArea(http, network);
        AddRecordArea(http, feed, recorder, actions);
        AddRegistryArea(http, this->settings, actions);
    }

    ~Engine()
    {
        Stop();
    }

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // The server cannot listen a second time, so a gateway serves once: after Stop it stays stopped.
    StartCode Start()
    {
        if (started)
        {
            return StartCode::AlreadyStarted;
        }

        const StartCode code = http.Start();
        if (code != StartCode::Ok)
        {
            return code;
        }

        started = true;
        feed.Start();
        network.Start();
        recorder.Start();
        return StartCode::Ok;
    }

    void Stop()
    {
        if (!started || stopped)
        {
            return;
        }

        stopped = true;
        // First the streams' writers, which end once the signal closes; then the server can stop its threads.
        signal.Close();
        http.Stop();
        feed.Stop();
        network.Stop();
        // After the server: no request can start a recording any more. A running one gets its last read.
        recorder.Stop();
    }

    int Port() const
    {
        return http.Port();
    }

private:
    Settings settings;
    ChangeSignal signal;
    ReportFeed feed;
    ActionLog actions;
    CommandSender sender;
    journal_client::JournalClient journal;
    NetworkFeed network;
    LogRecorder recorder;
    EventStream stream;
    HttpServer http;
    // Filled on the feed's thread, which Stop ends before any member goes.
    ServiceHistory history;
    bool started = false;
    bool stopped = false;
};

WebGateway::WebGateway(Settings settings)
    : engine{std::make_unique<Engine>(std::move(settings))}
{
}

WebGateway::~WebGateway() = default;

WebGateway::WebGateway(WebGateway&&) noexcept = default;

WebGateway& WebGateway::operator=(WebGateway&&) noexcept = default;

StartCode WebGateway::Start()
{
    return engine->Start();
}

void WebGateway::Stop()
{
    engine->Stop();
}

int WebGateway::Port() const
{
    return engine->Port();
}

StartCode ServeUntilSignalled(const Settings& settings)
{
    // Taken by sigwait instead of a handler, as the manager does. Blocked before the gateway's threads exist, so
    // each of them inherits it.
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
    sigset_t stopSignals;
    sigemptyset(&stopSignals);
    sigaddset(&stopSignals, SIGINT);
    sigaddset(&stopSignals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &stopSignals, nullptr);

    WebGateway gateway{settings};
    const StartCode code = gateway.Start();
    if (code != StartCode::Ok)
    {
        return code;
    }

    const std::string shown = IsWildcard(settings.listenAddress) ? MachineName() : AsHostName(settings.listenAddress);
    std::cout << "The page is at http://" << shown << ":" << gateway.Port() << "/ and shows the reports from "
              << settings.reports << ". Ctrl+C stops it." << std::endl;
    if (!IsLoopback(settings.listenAddress))
    {
        std::cout << "Anyone who reaches this port can see the services and their logs, start, stop and restart them, "
                  << "and record logs; registering follows RemoteRegistration. The name "
                  << "the page asks for is recorded with each action, not checked." << std::endl;
    }
    if (!settings.recordsFolder.empty())
    {
        std::cout << "Recordings of logs go into " << settings.recordsFolder << ", a folder for each." << std::endl;
    }

    int signum = 0;
    sigwait(&stopSignals, &signum);
    gateway.Stop();
    return StartCode::Ok;
}

} // namespace web_gateway
