#include "JournalClient.hpp"

#include "ConfigSection.hpp"
#include "JournalServer.hpp"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include <zmq.hpp>
#include <zmq_addon.hpp>

namespace journal_client
{

namespace
{

constexpr std::string_view replacement_character = "\xEF\xBF\xBD";
constexpr std::string_view hex_digits = "0123456789abcdef";
constexpr std::int64_t micros_per_second = 1000000;
constexpr int first_year = 1;
constexpr int last_year = 9999;
// Below 2^63, so a number smaller than this fits std::int64_t.
constexpr double largest_whole_double = 9.2e18;
// syslog's priorities, which journald keeps as PRIORITY: emerg to debug.
constexpr std::int64_t highest_priority = 0;
constexpr std::int64_t lowest_priority = 7;
// The manager names each service's cgroup task_<ProcessName>, and its own task_pm.
constexpr std::string_view task_prefix = "task_";

// What Python's str.strip() removes in ASCII: the blanks, and the separators U+001C to U+001F.
bool IsAsciiSpace(char32_t c)
{
    return c == ' ' || (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x1F);
}

// What Python's str.strip() removes beyond ASCII.
bool IsUnicodeSpace(char32_t c)
{
    return c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}

// The code point at the start of valid UTF-8 text, and how many bytes it takes.
char32_t FirstCodePoint(std::string_view text, std::size_t& length)
{
    const auto lead = static_cast<unsigned char>(text[0]);
    length = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    if (length > text.size())
    {
        length = 1;
        return lead;
    }

    char32_t c = length == 1 ? lead : length == 2 ? lead & 0x1F : length == 3 ? lead & 0x0F : lead & 0x07;
    for (std::size_t i = 1; i < length; ++i)
    {
        c = (c << 6) | (static_cast<unsigned char>(text[i]) & 0x3F);
    }

    return c;
}

// Where the code point that ends valid UTF-8 text starts.
std::size_t LastCodePointStart(std::string_view text)
{
    std::size_t start = text.size() - 1;
    while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80 && text.size() - start < 4)
    {
        --start;
    }

    return start;
}

// Python's str.strip(): the text without whitespace at either end.
std::string_view PythonStrip(std::string_view text)
{
    while (!text.empty())
    {
        std::size_t length = 0;
        const char32_t c = FirstCodePoint(text, length);
        if (!IsAsciiSpace(c) && !IsUnicodeSpace(c))
        {
            break;
        }

        text.remove_prefix(length);
    }

    while (!text.empty())
    {
        const std::size_t start = LastCodePointStart(text);
        std::size_t length = 0;
        const char32_t c = FirstCodePoint(text.substr(start), length);
        if (!IsAsciiSpace(c) && !IsUnicodeSpace(c))
        {
            break;
        }

        text.remove_suffix(text.size() - start);
    }

    return text;
}

// Python's bytes.decode("utf-8", errors="replace"): each longest start of a valid sequence that does not go on, and
// each byte that starts none, becomes one U+FFFD.
std::string ReplaceInvalidUtf8(std::string_view bytes)
{
    std::string text{};
    text.reserve(bytes.size());
    std::size_t i = 0;
    while (i < bytes.size())
    {
        const auto lead = static_cast<unsigned char>(bytes[i]);
        std::size_t follow = 0;
        unsigned char low = 0x80;
        unsigned char high = 0xBF;
        if (lead < 0x80)
        {
            text += bytes[i];
            ++i;
            continue;
        }

        if (lead >= 0xC2 && lead <= 0xDF)
        {
            follow = 1;
        }
        else if (lead == 0xE0)
        {
            follow = 2;
            low = 0xA0;
        }
        else if (lead == 0xED)
        {
            follow = 2;
            high = 0x9F;
        }
        else if (lead >= 0xE1 && lead <= 0xEF)
        {
            follow = 2;
        }
        else if (lead == 0xF0)
        {
            follow = 3;
            low = 0x90;
        }
        else if (lead == 0xF4)
        {
            follow = 3;
            high = 0x8F;
        }
        else if (lead >= 0xF1 && lead <= 0xF3)
        {
            follow = 3;
        }
        else
        {
            text += replacement_character;
            ++i;
            continue;
        }

        std::size_t length = 1;
        while (length <= follow && i + length < bytes.size())
        {
            const auto next = static_cast<unsigned char>(bytes[i + length]);
            if (next < (length == 1 ? low : 0x80) || next > (length == 1 ? high : 0xBF))
            {
                break;
            }

            ++length;
        }

        if (length == follow + 1)
        {
            text.append(bytes.substr(i, length));
        }
        else
        {
            text += replacement_character;
        }

        i += length;
    }

    return text;
}

bool ReadHex4(std::string_view text, std::size_t at, char32_t& out)
{
    if (at + 4 > text.size())
    {
        return false;
    }

    char32_t value = 0;
    for (std::size_t i = at; i < at + 4; ++i)
    {
        const char c = text[i];
        const std::size_t digit = hex_digits.find(c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c);
        if (digit == std::string_view::npos)
        {
            return false;
        }

        value = value * 16 + static_cast<char32_t>(digit);
    }

    out = value;
    return true;
}

// JSON writes a character beyond U+FFFF as the two halves of its UTF-16 pair, each a \u escape. fkYAML turns each
// half into a character of its own, which is not UTF-8. The pair becomes one \U escape, which it reads as the one
// character, and a half without its other half becomes U+FFFD, so the texts stay UTF-8. journalctl writes no such
// escapes; it writes these characters as they are.
std::string JoinSurrogates(std::string_view line)
{
    std::string joined{};
    joined.reserve(line.size());
    std::size_t i = 0;
    while (i < line.size())
    {
        char32_t high = 0;
        if (line[i] != '\\' || i + 1 == line.size())
        {
            joined += line[i];
            ++i;
            continue;
        }

        if (line[i + 1] != 'u' || !ReadHex4(line, i + 2, high) || high < 0xD800 || high > 0xDFFF)
        {
            joined.append(line.substr(i, 2));
            i += 2;
            continue;
        }

        char32_t low = 0;
        if (high > 0xDBFF || line.substr(i + 6, 2) != "\\u" || !ReadHex4(line, i + 8, low) || low < 0xDC00 ||
            low > 0xDFFF)
        {
            joined += "\\uFFFD";
            i += 6;
            continue;
        }

        const char32_t c = 0x10000 + ((high - 0xD800) << 10) + (low - 0xDC00);
        joined += "\\U";
        for (int shift = 28; shift >= 0; shift -= 4)
        {
            joined += hex_digits[(c >> shift) & 0x0F];
        }

        i += 12;
    }

    return joined;
}

// Python's int() of a JSON value: a whole number, a fraction cut toward zero, a boolean, or a text of a whole number
// with blanks around it.
bool PythonInt(const config_section::ConfigValue& value, std::int64_t& out)
{
    if (value.kind == config_section::ValueKind::Boolean)
    {
        out = value.text == "true" ? 1 : 0;
        return true;
    }

    if (value.kind == config_section::ValueKind::Float)
    {
        const double number = std::strtod(value.text.c_str(), nullptr);
        if (!std::isfinite(number) || std::fabs(number) >= largest_whole_double)
        {
            return false;
        }

        out = static_cast<std::int64_t>(number);
        return true;
    }

    if (value.kind != config_section::ValueKind::Integer && value.kind != config_section::ValueKind::String)
    {
        return false;
    }

    std::string_view text = PythonStrip(value.text);
    if (!text.empty() && text.front() == '+')
    {
        text.remove_prefix(1);
        if (!text.empty() && text.front() == '-')
        {
            return false;
        }
    }

    std::int64_t number = 0;
    const std::from_chars_result read = std::from_chars(text.data(), text.data() + text.size(), number);
    if (text.empty() || read.ec != std::errc{} || read.ptr != text.data() + text.size())
    {
        return false;
    }

    out = number;
    return true;
}

bool IsTruthy(const config_section::ConfigValue& value)
{
    switch (value.kind)
    {
    case config_section::ValueKind::Null:
        return false;
    case config_section::ValueKind::Boolean:
        return value.text == "true";
    case config_section::ValueKind::Integer:
    case config_section::ValueKind::Float:
        return std::strtod(value.text.c_str(), nullptr) != 0.0;
    case config_section::ValueKind::String:
        return !value.text.empty();
    case config_section::ValueKind::Sequence:
    case config_section::ValueKind::Mapping:
        return !value.children.empty();
    }

    return false;
}

std::string PythonRepr(const config_section::ConfigValue& value);

// Python's repr() of a text: quoted, with a backslash before the quote and itself, and the control characters
// escaped.
std::string QuotedText(std::string_view text)
{
    const bool doubleQuotes = text.find('\'') != std::string_view::npos && text.find('"') == std::string_view::npos;
    const char quote = doubleQuotes ? '"' : '\'';
    std::string quoted(1, quote);
    while (!text.empty())
    {
        std::size_t length = 0;
        const char32_t c = FirstCodePoint(text, length);
        if (c == static_cast<char32_t>(quote) || c == '\\')
        {
            quoted += '\\';
            quoted += static_cast<char>(c);
        }
        else if (c == '\t' || c == '\n' || c == '\r')
        {
            quoted += c == '\t' ? "\\t" : c == '\n' ? "\\n" : "\\r";
        }
        else if (c < 0x20 || (c >= 0x7F && c <= 0xA0) || c == 0xAD)
        {
            quoted += "\\x";
            quoted += hex_digits[(c >> 4) & 0x0F];
            quoted += hex_digits[c & 0x0F];
        }
        else
        {
            quoted.append(text.substr(0, length));
        }

        text.remove_prefix(length);
    }

    quoted += quote;
    return quoted;
}

// Python's str() of a float: always with a fraction or an exponent, so 1.0 is "1.0".
std::string FloatText(const std::string& text)
{
    if (text.find_first_of(".eEn") == std::string::npos)
    {
        return text + ".0";
    }

    return text;
}

// Python's str() of a JSON value: a text as it is, the others as Python writes them.
std::string PythonStr(const config_section::ConfigValue& value)
{
    switch (value.kind)
    {
    case config_section::ValueKind::Null:
        return "None";
    case config_section::ValueKind::Boolean:
        return value.text == "true" ? "True" : "False";
    case config_section::ValueKind::Integer:
    case config_section::ValueKind::String:
        return value.text;
    case config_section::ValueKind::Float:
        return FloatText(value.text);
    case config_section::ValueKind::Sequence:
    case config_section::ValueKind::Mapping:
        return PythonRepr(value);
    }

    return value.text;
}

std::string PythonRepr(const config_section::ConfigValue& value)
{
    if (value.kind == config_section::ValueKind::String)
    {
        return QuotedText(value.text);
    }

    if (value.kind != config_section::ValueKind::Sequence && value.kind != config_section::ValueKind::Mapping)
    {
        return PythonStr(value);
    }

    const bool mapping = value.kind == config_section::ValueKind::Mapping;
    std::string repr = mapping ? "{" : "[";
    for (std::size_t i = 0; i < value.children.size(); ++i)
    {
        repr += i == 0 ? "" : ", ";
        if (mapping)
        {
            repr += QuotedText(value.keys[i]) + ": ";
        }

        repr += PythonRepr(value.children[i]);
    }

    repr += mapping ? "}" : "]";
    return repr;
}

// MESSAGE as Python's _decode_message() reads it: a text, nothing for null, a list of byte values decoded as UTF-8,
// and anything else as Python writes it.
std::string DecodeMessage(const config_section::ConfigValue* message)
{
    if (message == nullptr || message->kind == config_section::ValueKind::Null)
    {
        return std::string{};
    }

    if (message->kind != config_section::ValueKind::Sequence)
    {
        return PythonStr(*message);
    }

    std::string bytes{};
    bytes.reserve(message->children.size());
    for (const config_section::ConfigValue& item : message->children)
    {
        std::int64_t byte = 0;
        if (!PythonInt(item, byte))
        {
            return PythonStr(*message);
        }

        bytes += static_cast<char>(static_cast<unsigned char>(byte & 0xFF));
    }

    return ReplaceInvalidUtf8(bytes);
}

// Python's str(entry.get(key) or fallback).
std::string TextOr(const config_section::ConfigValue& entry, std::string_view key, std::string_view fallback)
{
    const config_section::ConfigValue* value = config_section::FindValue(entry, key);
    return value != nullptr && IsTruthy(*value) ? PythonStr(*value) : std::string{fallback};
}

// __REALTIME_TIMESTAMP in local time as journalctl -o short-iso writes it, or "?" when it is not a time.
std::string ShortIsoTime(const config_section::ConfigValue* realtime)
{
    std::int64_t micros = 0;
    if (realtime == nullptr || !PythonInt(*realtime, micros))
    {
        return "?";
    }

    // Python takes the second the microsecond is in, also before 1970.
    const std::int64_t seconds = micros / micros_per_second - (micros % micros_per_second < 0 ? 1 : 0);
    const auto when = static_cast<std::time_t>(seconds);
    std::tm local{};
    if (::localtime_r(&when, &local) == nullptr)
    {
        return "?";
    }

    // Python's datetime has no year outside these.
    const int year = local.tm_year + 1900;
    if (year < first_year || year > last_year)
    {
        return "?";
    }

    char text[64] = {};
    if (std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &local) == 0)
    {
        return "?";
    }

    return std::string{text};
}

// The line journalctl -o short-iso shows, as Python's _format_short_iso() writes it:
// "time host ident[pid]: message", without the host when there is none and without [pid] when there is no pid.
std::string ShortIsoText(const config_section::ConfigValue& entry, const std::optional<int>& pid,
                         const std::string& message)
{
    std::string text = ShortIsoTime(config_section::FindValue(entry, "__REALTIME_TIMESTAMP"));
    const std::string host{PythonStrip(TextOr(entry, "_HOSTNAME", ""))};
    if (!host.empty())
    {
        text += " " + host;
    }

    const config_section::ConfigValue* identifier = config_section::FindValue(entry, "SYSLOG_IDENTIFIER");
    const std::string ident{PythonStrip(identifier != nullptr && IsTruthy(*identifier)
                                            ? PythonStr(*identifier)
                                            : TextOr(entry, "_COMM", "unknown"))};
    text += " " + ident + (pid.has_value() ? "[" + std::to_string(*pid) + "]" : std::string{}) + ":";
    text += " " + message;
    return text;
}

// _PID as Python reads it: a value whose text is not blank, and that int() reads.
std::optional<int> PidOf(const config_section::ConfigValue& entry)
{
    const config_section::ConfigValue* value = config_section::FindValue(entry, "_PID");
    std::int64_t pid = 0;
    if (value == nullptr || value->kind == config_section::ValueKind::Null || PythonStrip(PythonStr(*value)).empty() ||
        !PythonInt(*value, pid) || pid < std::numeric_limits<int>::min() || pid > std::numeric_limits<int>::max())
    {
        return std::nullopt;
    }

    return static_cast<int>(pid);
}

std::optional<int> PriorityOf(const config_section::ConfigValue& entry)
{
    const config_section::ConfigValue* value = config_section::FindValue(entry, "PRIORITY");
    std::int64_t priority = 0;
    if (value == nullptr || !PythonInt(*value, priority) || priority < highest_priority || priority > lowest_priority)
    {
        return std::nullopt;
    }

    return static_cast<int>(priority);
}

// fkYAML reads JSON as the YAML it is. It also takes a flow mapping without its closing brace, which JSON does not, so
// the line must end with one. It takes a few other lines that are not JSON, such as a value without quotes;
// journalctl writes none of them.
bool ReadEntry(std::string_view line, JournalEntry& out)
{
    config_section::ConfigValue entry{};
    std::string error{};
    if (line.front() != '{' || line.back() != '}' ||
        config_section::ParseConfigText(JoinSurrogates(line), entry, error) != config_section::LoadCode::Ok ||
        entry.kind != config_section::ValueKind::Mapping)
    {
        return false;
    }

    JournalEntry read{};
    read.pid = PidOf(entry);
    read.message = DecodeMessage(config_section::FindValue(entry, "MESSAGE"));
    read.text = ShortIsoText(entry, read.pid, read.message);
    read.cursor = TextOr(entry, "__CURSOR", "");
    const config_section::ConfigValue* realtime = config_section::FindValue(entry, "__REALTIME_TIMESTAMP");
    std::int64_t micros = 0;
    read.realtimeUs = realtime != nullptr && PythonInt(*realtime, micros) ? micros : 0;
    read.priority = PriorityOf(entry);
    read.cgroup = TextOr(entry, "_SYSTEMD_CGROUP", "");
    out = std::move(read);
    return true;
}

std::vector<std::string_view> Split(std::string_view text, char separator)
{
    std::vector<std::string_view> parts{};
    while (true)
    {
        const std::size_t end = text.find(separator);
        parts.push_back(text.substr(0, end));
        if (end == std::string_view::npos)
        {
            return parts;
        }

        text.remove_prefix(end + 1);
    }
}

template <typename Number>
bool ReadNumber(std::string_view text, Number& out)
{
    const std::from_chars_result read = std::from_chars(text.data(), text.data() + text.size(), out);
    return !text.empty() && read.ec == std::errc{} && read.ptr == text.data() + text.size();
}

journal_server::ServiceCgroup& CgroupNamed(std::vector<journal_server::ServiceCgroup>& cgroups, std::string_view name)
{
    for (auto cgroup = cgroups.rbegin(); cgroup != cgroups.rend(); ++cgroup)
    {
        if (cgroup->name == name)
        {
            return *cgroup;
        }
    }

    journal_server::ServiceCgroup added{};
    added.name = std::string{name};
    cgroups.push_back(std::move(added));
    return cgroups.back();
}

std::string_view KindWord(journal_server::TargetKind kind)
{
    switch (kind)
    {
    case journal_server::TargetKind::Manager:
        return "manager";
    case journal_server::TargetKind::Service:
        return "service";
    case journal_server::TargetKind::Pid:
        return "pid";
    case journal_server::TargetKind::Services:
        return "services";
    }

    return "manager";
}

// Waits for the socket to have something to read, until the deadline. A signal does not end the wait.
bool WaitForAnswer(zmq::socket_t& socket, std::chrono::steady_clock::time_point deadline)
{
    while (true)
    {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0)
        {
            return false;
        }

        zmq::pollitem_t items[] = {{socket.handle(), 0, ZMQ_POLLIN, 0}};
        try
        {
            zmq::poll(items, 1, left);
        }
        catch (const zmq::error_t& error)
        {
            if (error.num() != EINTR)
            {
                throw;
            }
        }

        if ((items[0].revents & ZMQ_POLLIN) != 0)
        {
            return true;
        }
    }
}

} // namespace

std::vector<JournalEntry> ParseJournalJson(std::string_view text)
{
    std::vector<JournalEntry> entries{};
    for (const std::string_view raw : Split(text, '\n'))
    {
        // As Python: the output is decoded first, invalid bytes becoming U+FFFD, then each line is stripped and read.
        const std::string decoded = ReplaceInvalidUtf8(raw);
        const std::string_view line = PythonStrip(decoded);
        JournalEntry entry{};
        if (!line.empty() && ReadEntry(line, entry))
        {
            entries.push_back(std::move(entry));
        }
    }

    return entries;
}

std::optional<std::string> ServiceOfCgroup(std::string_view cgroup)
{
    const std::size_t slash = cgroup.rfind('/');
    const std::string_view leaf = slash == std::string_view::npos ? cgroup : cgroup.substr(slash + 1);
    if (leaf.size() <= task_prefix.size() || leaf.substr(0, task_prefix.size()) != task_prefix)
    {
        return std::nullopt;
    }

    return std::string{leaf.substr(task_prefix.size())};
}

std::vector<journal_server::ServiceCgroup> ParseMembers(std::string_view payload)
{
    std::vector<journal_server::ServiceCgroup> cgroups{};
    for (const std::string_view line : Split(payload, '\n'))
    {
        const std::vector<std::string_view> fields = Split(line, '\t');
        if (fields[0] == "cgroup" && fields.size() >= 2)
        {
            CgroupNamed(cgroups, fields[1]);
            continue;
        }

        journal_server::CgroupMember member{};
        if (fields[0] != "pid" || fields.size() < 6 || !ReadNumber(fields[2], member.pid) ||
            !ReadNumber(fields[3], member.rssBytes))
        {
            continue;
        }

        member.comm = std::string{fields[4]};
        member.cmdline = std::string{fields[5]};
        CgroupNamed(cgroups, fields[1]).members.push_back(std::move(member));
    }

    return cgroups;
}

// Thread-safe, unlike the sockets made on it.
struct JournalClient::Context
{
    zmq::context_t zmqContext{1};
};

JournalClient::JournalClient(std::string endpoint, std::chrono::milliseconds timeout)
    : endpoint{std::move(endpoint)},
      timeout{timeout},
      context{std::make_unique<Context>()}
{
}

JournalClient::~JournalClient() = default;

JournalClient::JournalClient(JournalClient&& other) noexcept = default;

JournalClient& JournalClient::operator=(JournalClient&& other) noexcept = default;

AnswerCode JournalClient::Ask(const std::vector<std::string>& frames, std::string& out) const
{
    if (!context)
    {
        out = "the journal client was moved from";
        return AnswerCode::BadEndpoint;
    }

    std::vector<zmq::message_t> reply{};
    try
    {
        // A REQ socket that got no answer refuses to send again, so each request has a socket of its own.
        zmq::socket_t socket{context->zmqContext, zmq::socket_type::req};
        socket.set(zmq::sockopt::linger, 0);
        try
        {
            socket.connect(endpoint);
        }
        catch (const zmq::error_t& error)
        {
            out = "cannot connect to the journal server at " + endpoint + ": " + error.what();
            return AnswerCode::BadEndpoint;
        }

        // Without ZMQ_IMMEDIATE, connect() has made the pipe, so the request is queued at once even before the
        // connection is made.
        const std::vector<std::string> sent = frames.empty() ? std::vector<std::string>{std::string{}} : frames;
        for (std::size_t i = 0; i < sent.size(); ++i)
        {
            const zmq::send_flags more = i + 1 < sent.size() ? zmq::send_flags::sndmore : zmq::send_flags::none;
            if (!socket.send(zmq::buffer(sent[i]), more | zmq::send_flags::dontwait).has_value())
            {
                out = "the request to the journal server at " + endpoint + " could not be sent";
                return AnswerCode::NoAnswer;
            }
        }

        if (!WaitForAnswer(socket, std::chrono::steady_clock::now() + timeout) ||
            !zmq::recv_multipart(socket, std::back_inserter(reply), zmq::recv_flags::dontwait).has_value())
        {
            out = "no answer from the journal server at " + endpoint + " within " + std::to_string(timeout.count()) +
                  " ms";
            return AnswerCode::NoAnswer;
        }
    }
    catch (const zmq::error_t& error)
    {
        out = "no answer from the journal server at " + endpoint + ": " + error.what();
        return AnswerCode::NoAnswer;
    }

    const std::string status = reply.size() == 2 ? reply[0].to_string() : std::string{};
    if (status != "ok" && status != "error")
    {
        out = "the answer from " + endpoint + " is not a journal server's answer";
        return AnswerCode::BadReply;
    }

    out = reply[1].to_string();
    return status == "ok" ? AnswerCode::Ok : AnswerCode::Refused;
}

AnswerCode JournalClient::ReadVersion(std::string& out) const
{
    return Ask({"version"}, out);
}

AnswerCode JournalClient::ReadJournal(const journal_server::JournalRequest& request, std::string& out) const
{
    return Ask({"journal", std::string{KindWord(request.kind)}, request.value, std::to_string(request.lines),
                request.afterCursor},
               out);
}

AnswerCode JournalClient::ReadUnitStatus(std::string& out) const
{
    return Ask({"unit-status"}, out);
}

AnswerCode JournalClient::ReadMembers(std::string& out) const
{
    return Ask({"members"}, out);
}

} // namespace journal_client
