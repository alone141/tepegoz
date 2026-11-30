#include "LogRecorder.hpp"
#include "JournalClient.hpp"
#include "JournalServer.hpp"
#include "ServiceRegistry.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace web_gateway
{

namespace
{

// As the journal server takes a service's name.
constexpr std::size_t max_record_name_bytes = 63;
constexpr std::size_t max_file_name_bytes = 255;
constexpr std::string_view file_suffix = ".log";
// YYYYmmdd_HHMMSS
constexpr std::size_t stamp_length = 15;
constexpr std::size_t date_length = 8;
// Recordings begun within the same second get _2, _3 and on after the time.
constexpr int max_recordings_per_second = 1000;
constexpr std::size_t max_number_digits = 4;
// Lines asked for per read: the most the journal server gives, as Göz asks.
constexpr int follow_lines = journal_server::max_lines;
// Reads in a row of a journal that is behind, per round, as Göz: a busy one catches up without holding up the rest.
constexpr int max_reads_per_round = 10;
constexpr std::uint64_t bytes_per_megabyte = 1024 * 1024;
constexpr unsigned char first_printable = 0x20;
constexpr unsigned char delete_character = 0x7f;

using Clock = std::chrono::system_clock;

struct FileCloser
{
    void operator()(std::FILE* file) const
    {
        std::fclose(file);
    }
};

using File = std::unique_ptr<std::FILE, FileCloser>;

// One journal of the running recording, as the recording's thread follows it.
struct Journal
{
    bool manager = false;
    std::string name;
    std::string fileName;
    std::filesystem::path path;
    File file;
    std::string cursor;
    // The first read is done: what comes after it is new.
    bool started = false;
    std::uint64_t lines = 0;
    std::uint64_t bytes = 0;
    std::string error;
};

enum class ReadCode
{
    Ok,
    Refused,
    NoServer,
};

bool HasControlCharacter(std::string_view text)
{
    return std::any_of(text.begin(), text.end(), [](char c)
        {
            const unsigned char byte = static_cast<unsigned char>(c);
            return byte < first_printable || byte == delete_character;
        });
}

bool IsDigits(std::string_view text)
{
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// YYYYmmdd_HHMMSS, with _N after it when another recording began within the same second.
bool IsRecordingId(std::string_view id)
{
    if (id.size() < stamp_length)
    {
        return false;
    }

    const std::string_view stamp = id.substr(0, stamp_length);
    if (!IsDigits(stamp.substr(0, date_length)) || stamp[date_length] != '_' || !IsDigits(stamp.substr(date_length + 1)))
    {
        return false;
    }

    const std::string_view number = id.substr(stamp_length);
    return number.empty() || (number.size() <= max_number_digits + 1 && number[0] == '_' && IsDigits(number.substr(1)));
}

bool IsRecordableName(std::string_view name)
{
    return !name.empty() && name.size() <= max_record_name_bytes && name.find('/') == std::string_view::npos &&
           name.find("..") == std::string_view::npos && !HasControlCharacter(name);
}

bool IsRecordFileName(std::string_view name)
{
    return name.size() > file_suffix.size() && name.size() <= max_file_name_bytes && name.ends_with(file_suffix) &&
           name.find('/') == std::string_view::npos && name.find("..") == std::string_view::npos &&
           !HasControlCharacter(name);
}

std::string ErrorText(int number)
{
    return std::error_code{number, std::generic_category()}.message();
}

// The local time as Göz names its files: YYYYmmdd_HHMMSS.
std::string LocalStamp(Clock::time_point when)
{
    const std::time_t seconds = Clock::to_time_t(when);
    std::tm local{};
    char text[32]{};
    if (::localtime_r(&seconds, &local) == nullptr || std::strftime(text, sizeof(text), "%Y%m%d_%H%M%S", &local) == 0)
    {
        return "00000000_000000";
    }

    return std::string{text};
}

template <typename Unit>
std::int64_t SinceEpoch(Clock::time_point when)
{
    return std::chrono::duration_cast<Unit>(when.time_since_epoch()).count();
}

std::vector<RecordFile> RecordFiles(const std::filesystem::path& folder)
{
    std::vector<RecordFile> files{};
    std::error_code error{};
    for (std::filesystem::directory_iterator entry{folder, error}; !error && entry != std::filesystem::directory_iterator{};
         entry.increment(error))
    {
        const std::string name = entry->path().filename().string();
        std::error_code statusError{};
        if (!IsRecordFileName(name) ||
            entry->symlink_status(statusError).type() != std::filesystem::file_type::regular)
        {
            continue;
        }

        std::error_code sizeError{};
        const std::uintmax_t bytes = entry->file_size(sizeError);
        files.push_back(RecordFile{name, sizeError ? 0 : static_cast<std::uint64_t>(bytes)});
    }

    std::sort(files.begin(), files.end(), [](const RecordFile& a, const RecordFile& b) { return a.name < b.name; });
    return files;
}

// out is the folder's name on success and why there is none otherwise, as for StartRecording.
RecordCode MakeRecordingFolder(const std::filesystem::path& root, const std::string& stamp, std::string& out)
{
    std::error_code error{};
    std::filesystem::create_directories(root, error);
    if (error)
    {
        out = "cannot make " + root.string() + ": " + error.message();
        return RecordCode::FolderFailed;
    }

    for (int number = 1; number <= max_recordings_per_second; ++number)
    {
        const std::string id = number == 1 ? stamp : stamp + "_" + std::to_string(number);
        if (std::filesystem::create_directory(root / id, error))
        {
            out = id;
            return RecordCode::Ok;
        }

        if (error)
        {
            out = "cannot make " + (root / id).string() + ": " + error.message();
            return RecordCode::FolderFailed;
        }
    }

    out = "cannot make a folder in " + root.string() + ": too many recordings began within one second";
    return RecordCode::FolderFailed;
}

void Open(Journal& journal)
{
    errno = 0;
    journal.file = File{std::fopen(journal.path.c_str(), "ab")};
    if (!journal.file)
    {
        journal.error = "cannot write " + journal.fileName + ": " + ErrorText(errno);
    }
}

void Append(Journal& journal, const std::string& text, std::uint64_t lines)
{
    if (text.empty())
    {
        return;
    }

    errno = 0;
    const std::size_t written = std::fwrite(text.data(), 1, text.size(), journal.file.get());
    const bool flushed = std::fflush(journal.file.get()) == 0;
    journal.bytes += written;
    if (written != text.size() || !flushed)
    {
        journal.error = "cannot write " + journal.fileName + ": " + ErrorText(errno);
        std::clearerr(journal.file.get());
        return;
    }

    journal.lines += lines;
}

// Reads what the journal got since the read before, again while it is behind, and adds the lines to its file. The
// first read takes the newest lines and keeps those written from sinceUs on, as Göz's JournalFollower does, so a
// server that answers late loses nothing written since.
ReadCode Follow(const journal_client::JournalClient& client, Journal& journal, std::int64_t sinceUs)
{
    if (!journal.file)
    {
        Open(journal);
        if (!journal.file)
        {
            return ReadCode::Ok;
        }
    }

    for (int read = 0; read < max_reads_per_round; ++read)
    {
        journal_server::JournalRequest request{};
        request.kind = journal.manager ? journal_server::TargetKind::Manager : journal_server::TargetKind::Service;
        request.value = journal.manager ? std::string{} : journal.name;
        request.lines = follow_lines;
        request.afterCursor = journal.cursor;
        std::string out{};
        const journal_client::AnswerCode code = client.ReadJournal(request, out);
        if (code != journal_client::AnswerCode::Ok)
        {
            journal.error = out;
            return code == journal_client::AnswerCode::Refused ? ReadCode::Refused : ReadCode::NoServer;
        }

        const std::vector<journal_client::JournalEntry> entries = journal_client::ParseJournalJson(out);
        // Before its first line, an empty journal leaves no cursor: all it gets later is new.
        if (!entries.empty() && !entries.back().cursor.empty())
        {
            journal.cursor = entries.back().cursor;
        }

        const bool first = !journal.started;
        journal.started = true;
        journal.error.clear();
        std::string text{};
        std::uint64_t lines = 0;
        for (const journal_client::JournalEntry& entry : entries)
        {
            if (!first || entry.realtimeUs >= sinceUs)
            {
                text += entry.text + "\n";
                ++lines;
            }
        }
        Append(journal, text, lines);

        const bool behind = entries.size() >= static_cast<std::size_t>(follow_lines);
        if (first || !behind || !journal.error.empty())
        {
            return ReadCode::Ok;
        }
    }

    return ReadCode::Ok;
}

std::uint64_t TotalBytes(const std::vector<Journal>& journals)
{
    std::uint64_t total = 0;
    for (const Journal& journal : journals)
    {
        total += journal.bytes;
    }
    return total;
}

// One round: each journal once, more while it is behind, until the files hold maxBytes. A server that does not answer
// ends the round, since the journals after would wait as long.
ReadCode ReadAll(const journal_client::JournalClient& client, std::vector<Journal>& journals, std::int64_t sinceUs,
                 std::uint64_t maxBytes)
{
    for (Journal& journal : journals)
    {
        if (TotalBytes(journals) >= maxBytes)
        {
            return ReadCode::Ok;
        }

        if (Follow(client, journal, sinceUs) == ReadCode::NoServer)
        {
            for (Journal& other : journals)
            {
                other.error = journal.error;
            }
            return ReadCode::NoServer;
        }
    }

    return ReadCode::Ok;
}

std::string TextOrNull(const std::string& text)
{
    return text.empty() ? std::string{"null"} : service_registry::JsonString(text);
}

std::string SizeText(std::uint64_t bytes)
{
    if (bytes >= bytes_per_megabyte && bytes % bytes_per_megabyte == 0)
    {
        return std::to_string(bytes / bytes_per_megabyte) + " MB";
    }

    return std::to_string(bytes) + " bytes";
}

} // namespace

LogRecorder::LogRecorder(RecorderSettings settings, ChangeSignal& signal)
    : settings{std::move(settings)}
    , signal{signal}
{
}

LogRecorder::~LogRecorder()
{
    Stop();
}

void LogRecorder::Start()
{
    {
        // Off, nothing is ever recorded, so no thread is needed.
        const std::lock_guard<std::mutex> lock{mutex};
        if (serving || settings.folder.empty())
        {
            return;
        }

        serving = true;
        quitting = false;
    }

    thread = std::thread{[this] { Run(); }};
    Publish();
}

void LogRecorder::Stop()
{
    {
        const std::lock_guard<std::mutex> lock{mutex};
        quitting = true;
    }
    changed.notify_all();
    if (thread.joinable())
    {
        thread.join();
    }

    {
        // A recording started while no thread ran was never followed: its files are made, and stay empty.
        const std::lock_guard<std::mutex> lock{mutex};
        End("stopped when tepegoz web stopped");
    }
    Publish();
}

RecordCode LogRecorder::StartRecording(const RecordChoice& choice, const std::string& user, std::string& out)
{
    if (settings.folder.empty())
    {
        out = "recording is off: tepegoz web was started without --records";
        return RecordCode::Off;
    }

    std::vector<std::string> names{};
    if (choice.manager)
    {
        names.emplace_back(manager_record_name);
    }

    for (const std::string& service : choice.services)
    {
        if (!IsRecordableName(service) || service == manager_record_name)
        {
            out = "no file can be named after the service " + service;
            return RecordCode::BadName;
        }

        if (std::find(names.begin() + (choice.manager ? 1 : 0), names.end(), service) == names.end())
        {
            names.push_back(service);
        }
    }

    if (names.empty())
    {
        out = "nothing is chosen to record";
        return RecordCode::NothingChosen;
    }

    std::string id{};
    {
        const std::lock_guard<std::mutex> lock{mutex};
        if (running.has_value())
        {
            out = "recording " + running->id + " runs already";
            return RecordCode::AlreadyRecording;
        }

        const Clock::time_point now = Clock::now();
        const std::string stamp = LocalStamp(now);
        const std::filesystem::path root{settings.folder};
        const RecordCode made = MakeRecordingFolder(root, stamp, id);
        if (made != RecordCode::Ok)
        {
            out = id;
            return made;
        }

        Running started{};
        started.id = id;
        started.startedMs = SinceEpoch<std::chrono::milliseconds>(now);
        started.sinceUs = SinceEpoch<std::chrono::microseconds>(now);
        started.startedBy = user;
        for (std::size_t i = 0; i < names.size(); ++i)
        {
            JournalState journal{};
            journal.manager = choice.manager && i == 0;
            journal.name = names[i];
            journal.file = names[i] + "_" + stamp + std::string{file_suffix};
            const std::filesystem::path path = root / id / journal.file;
            errno = 0;
            const File created{std::fopen(path.c_str(), "ab")};
            if (!created)
            {
                out = "cannot make " + path.string() + ": " + ErrorText(errno);
                return RecordCode::FolderFailed;
            }

            started.journals.push_back(journal);
        }

        running = std::move(started);
        startAsked = true;
    }

    changed.notify_all();
    Publish();
    out = id;
    return RecordCode::Ok;
}

RecordCode LogRecorder::StopRecording(const std::string& user, std::string& out)
{
    {
        std::unique_lock<std::mutex> lock{mutex};
        if (!running.has_value() || stopAsked)
        {
            out = running.has_value() ? "recording " + running->id + " is being stopped" : "no recording runs";
            return RecordCode::NotRecording;
        }

        const std::string id = running->id;
        stopAsked = true;
        stoppedBy = user;
        changed.notify_all();
        changed.wait(lock, [this, &id] { return !serving || !running.has_value() || running->id != id; });
        if (running.has_value() && running->id == id)
        {
            End("stopped by " + user);
        }
        out = id;
    }

    Publish();
    return RecordCode::Ok;
}

std::vector<RecordFolder> LogRecorder::List() const
{
    std::vector<RecordFolder> folders{};
    if (settings.folder.empty())
    {
        return folders;
    }

    // A folder not made yet has no recordings.
    std::error_code error{};
    for (std::filesystem::directory_iterator entry{settings.folder, error};
         !error && entry != std::filesystem::directory_iterator{}; entry.increment(error))
    {
        const std::string name = entry->path().filename().string();
        std::error_code statusError{};
        if (!IsRecordingId(name) ||
            entry->symlink_status(statusError).type() != std::filesystem::file_type::directory)
        {
            continue;
        }

        folders.push_back(RecordFolder{name, RecordFiles(entry->path())});
    }

    std::sort(folders.begin(), folders.end(), [](const RecordFolder& a, const RecordFolder& b) { return a.id > b.id; });
    return folders;
}

std::optional<std::string> LogRecorder::FilePath(std::string_view id, std::string_view file) const
{
    if (!IsRecordingId(id) || !IsRecordFileName(file))
    {
        return std::nullopt;
    }

    for (const RecordFolder& folder : List())
    {
        if (folder.id != id)
        {
            continue;
        }

        for (const RecordFile& listed : folder.files)
        {
            if (listed.name == file)
            {
                return (std::filesystem::path{settings.folder} / folder.id / listed.name).string();
            }
        }
    }

    return std::nullopt;
}

std::string LogRecorder::Json() const
{
    const std::vector<RecordFolder> folders = List();
    std::optional<Running> now{};
    std::vector<Known> before{};
    {
        const std::lock_guard<std::mutex> lock{mutex};
        now = running;
        before = known;
    }

    std::string runningJson{"null"};
    if (now.has_value())
    {
        std::string journals{"["};
        for (const JournalState& journal : now->journals)
        {
            service_registry::JsonObject item{};
            item.AddFlag("manager", journal.manager);
            item.AddText("name", journal.name);
            item.AddText("file", journal.file);
            item.AddNumber("lines", static_cast<long long>(journal.lines));
            item.AddJson("error", TextOrNull(journal.error));
            journals += (journals.size() > 1 ? "," : "") + item.Text();
        }
        journals += "]";

        service_registry::JsonObject object{};
        object.AddText("id", now->id);
        object.AddNumber("startedMs", now->startedMs);
        object.AddText("startedBy", now->startedBy);
        object.AddJson("journals", journals);
        runningJson = object.Text();
    }

    std::string recordings{"["};
    for (const RecordFolder& folder : folders)
    {
        const bool isRunning = now.has_value() && now->id == folder.id;
        const auto knownOne = std::find_if(before.begin(), before.end(),
                                           [&folder](const Known& entry) { return entry.id == folder.id; });
        std::string startedBy = isRunning ? now->startedBy : std::string{};
        std::string ended{};
        if (knownOne != before.end())
        {
            startedBy = knownOne->startedBy;
            ended = knownOne->ended;
        }

        std::string files{"["};
        std::uint64_t bytes = 0;
        for (const RecordFile& file : folder.files)
        {
            service_registry::JsonObject item{};
            item.AddText("name", file.name);
            item.AddNumber("bytes", static_cast<long long>(file.bytes));
            files += (files.size() > 1 ? "," : "") + item.Text();
            bytes += file.bytes;
        }
        files += "]";

        service_registry::JsonObject object{};
        object.AddText("id", folder.id);
        object.AddFlag("running", isRunning);
        object.AddJson("startedBy", TextOrNull(startedBy));
        object.AddJson("ended", TextOrNull(ended));
        object.AddNumber("bytes", static_cast<long long>(bytes));
        object.AddJson("files", files);
        recordings += (recordings.size() > 1 ? "," : "") + object.Text();
    }
    recordings += "]";

    service_registry::JsonObject object{};
    object.AddFlag("enabled", !settings.folder.empty());
    object.AddText("folder", settings.folder);
    object.AddNumber("maxBytes", static_cast<long long>(settings.maxBytes));
    object.AddJson("running", runningJson);
    object.AddJson("recordings", recordings);
    return object.Text();
}

void LogRecorder::AppendNew(std::uint64_t& mark, bool, std::string& out) const
{
    // Off, nothing changes: the page reads that once from Json.
    const std::lock_guard<std::mutex> lock{publishMutex};
    if (settings.folder.empty() || sequence == 0 || mark == sequence)
    {
        return;
    }

    out += "event: records\ndata: " + published + "\n\n";
    mark = sequence;
}

void LogRecorder::Run()
{
    const journal_client::JournalClient client{settings.journal, settings.readTimeout};
    std::vector<Journal> journals{};
    std::int64_t sinceUs = 0;
    bool serverSilent = false;
    std::unique_lock<std::mutex> lock{mutex};
    while (true)
    {
        if (startAsked && running.has_value())
        {
            startAsked = false;
            journals.clear();
            for (const JournalState& state : running->journals)
            {
                Journal journal{};
                journal.manager = state.manager;
                journal.name = state.name;
                journal.fileName = state.file;
                journal.path = std::filesystem::path{settings.folder} / running->id / state.file;
                Open(journal);
                journals.push_back(std::move(journal));
            }
            sinceUs = running->sinceUs;
            serverSilent = false;
        }

        // Asked before the round, so the round is the last read; one asked during it gets a round of its own.
        const bool ending = stopAsked || quitting;
        if (!journals.empty() && running.has_value())
        {
            lock.unlock();
            // The last read is skipped when the server did not answer the round before: it would wait as long again.
            if (!(ending && serverSilent))
            {
                serverSilent = ReadAll(client, journals, sinceUs, settings.maxBytes) == ReadCode::NoServer;
            }
            const bool full = TotalBytes(journals) >= settings.maxBytes;
            lock.lock();

            for (std::size_t i = 0; i < journals.size() && i < running->journals.size(); ++i)
            {
                running->journals[i].lines = journals[i].lines;
                running->journals[i].error = journals[i].error;
            }

            if (ending || full)
            {
                journals.clear();
                const std::string limit = "stopped at the limit of " + SizeText(settings.maxBytes);
                End(!ending ? limit : stopAsked ? "stopped by " + stoppedBy : "stopped when tepegoz web stopped");
            }

            lock.unlock();
            Publish();
            lock.lock();
            changed.notify_all();
        }

        if (quitting && journals.empty())
        {
            break;
        }

        changed.wait_for(lock, settings.period, [this] { return quitting || startAsked || stopAsked; });
    }

    serving = false;
    lock.unlock();
    changed.notify_all();
}

void LogRecorder::End(const std::string& ended)
{
    if (!running.has_value())
    {
        return;
    }

    known.push_back(Known{running->id, running->startedBy, ended});
    running.reset();
    startAsked = false;
    stopAsked = false;
    stoppedBy.clear();
}

void LogRecorder::Publish()
{
    bool changedState = false;
    {
        const std::lock_guard<std::mutex> lock{publishMutex};
        std::string json = Json();
        if (sequence == 0 || json != published)
        {
            published = std::move(json);
            ++sequence;
            changedState = true;
        }
    }

    if (changedState)
    {
        signal.Bump();
    }
}

} // namespace web_gateway
