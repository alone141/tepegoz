#pragma once

#include "EventStream.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace web_gateway
{

// The manager's own journal is recorded under its reserved ProcessName, which no service can have.
constexpr std::string_view manager_record_name = "pm";
// How often a recording reads its journals, as often as Göz does.
constexpr std::chrono::milliseconds record_period{2000};
// A recording stops by itself once its files hold this much together, so one left running cannot fill the disk.
constexpr std::uint64_t max_recording_bytes = 1024ULL * 1024 * 1024;
// How long a read waits for the journal server, which gives journalctl 5 s.
constexpr std::chrono::milliseconds record_read_timeout{7000};

// What a recording follows.
struct RecordChoice
{
    // The manager's own journal.
    bool manager = false;
    // Services' journals, by ProcessName.
    std::vector<std::string> services;
};

// Where a recorder writes and reads, and its limits.
struct RecorderSettings
{
    // The folder that holds a folder per recording. Empty: recording is off.
    std::string folder;
    // The manager's journal server.
    std::string journal;
    std::chrono::milliseconds period = record_period;
    std::uint64_t maxBytes = max_recording_bytes;
    std::chrono::milliseconds readTimeout = record_read_timeout;
};

enum class RecordCode
{
    Ok,
    Off,
    NothingChosen,
    BadName,
    AlreadyRecording,
    NotRecording,
    FolderFailed,
};

// One file of a recording, as it is on disk.
struct RecordFile
{
    std::string name;
    std::uint64_t bytes = 0;
};

// One recording's folder, as it is on disk.
struct RecordFolder
{
    std::string id;
    std::vector<RecordFile> files;
};

// Records journals into files on this machine, as Göz does on its own: each chosen journal is followed from the
// moment the recording starts, by its cursor, and every new line goes to the journal's file, as journalctl -o
// short-iso prints it. A recording is a folder under the records folder, named by the local time it started, with a
// file per journal. One recording runs at a time, on a thread of its own, whether or not a page is open. Safe to use
// from several threads. As a part of the event stream it sends the recordings whenever they change.
class LogRecorder : public StreamPart
{
public:
    /**
     * @brief Keep the settings. Nothing is read or written before Start.
     * @param settings Where the recordings go, the journal server, and the limits.
     * @param signal Bumped when the recordings change.
     */
    LogRecorder(RecorderSettings settings, ChangeSignal& signal);

    /**
     * @brief End a running recording and stop the thread.
     */
    ~LogRecorder() override;

    LogRecorder(const LogRecorder&) = delete;
    LogRecorder& operator=(const LogRecorder&) = delete;

    /**
     * @brief Begin the thread that records. Does nothing when it runs already, or without a records folder.
     */
    void Start();

    // Stopping cannot fail, so it returns nothing.
    /**
     * @brief End a running recording after one last read of its journals, and wait for the thread.
     */
    void Stop();

    /**
     * @brief Begin a recording: its folder and an empty file per journal are made at once, and the lines are
     *        written from this moment on.
     * @param choice The journals to record. Each service's name must make a file name: no '/', no "..", no control
     *        character, at most 63 bytes.
     * @param user The name of who starts it.
     * @param out Receives the recording's id on Ok, and why there is none otherwise.
     * @return RecordCode::Ok; Off without a records folder; NothingChosen; BadName; AlreadyRecording;
     *         FolderFailed when the folder or a file cannot be made.
     */
    RecordCode StartRecording(const RecordChoice& choice, const std::string& user, std::string& out);

    /**
     * @brief End the running recording after one last read of its journals, and wait until its files are closed.
     * @param user The name of who stops it.
     * @param out Receives the recording's id on Ok, and why there is none otherwise.
     * @return RecordCode::Ok, or NotRecording when none runs or it is being stopped.
     */
    RecordCode StopRecording(const std::string& user, std::string& out);

    /**
     * @brief List the recordings in the records folder: each folder named as a recording, with its .log files.
     * @return The recordings, newest first, each with its files by name. Links and other entries are left out.
     */
    std::vector<RecordFolder> List() const;

    /**
     * @brief Find a file of a recording in List.
     * @param id The recording, as List names it.
     * @param file The file, as List names it.
     * @return The file's path, built from the names List found, or std::nullopt when List has no such file.
     */
    std::optional<std::string> FilePath(std::string_view id, std::string_view file) const;

    /**
     * @brief Write the recorder's state as the page reads it.
     * @return {"enabled", "folder", "maxBytes", "running", "recordings"}: running is null or the running
     *         recording with its journals; recordings is List with what the recorder knows of each.
     */
    std::string Json() const;

    /**
     * @brief Append a "records" event with Json when it changed since the stream had it. With recording off there
     *        is none: nothing changes then.
     * @param mark The number of the last state the stream had.
     * @param quiet Not used: the state is sent as it changes.
     * @param out Receives the event, when there is one.
     */
    void AppendNew(std::uint64_t& mark, bool quiet, std::string& out) const override;

private:
    // One journal of the running recording, as the page sees it.
    struct JournalState
    {
        bool manager = false;
        std::string name;
        std::string file;
        std::uint64_t lines = 0;
        std::string error;
    };

    struct Running
    {
        std::string id;
        std::int64_t startedMs = 0;
        // The lines kept are those written from here on, by the journal's clock, which is this machine's.
        std::int64_t sinceUs = 0;
        std::string startedBy;
        std::vector<JournalState> journals;
    };

    // A recording made since the gateway started: who started it, and how it ended.
    struct Known
    {
        std::string id;
        std::string startedBy;
        std::string ended;
    };

    void Run();
    void End(const std::string& ended);
    void Publish();

    RecorderSettings settings;
    ChangeSignal& signal;
    std::thread thread;
    mutable std::mutex mutex;
    std::condition_variable changed;
    // Under the mutex: whether the thread runs, what it is asked, the running recording and the ones before.
    bool serving = false;
    bool quitting = false;
    bool startAsked = false;
    bool stopAsked = false;
    std::string stoppedBy;
    std::optional<Running> running;
    std::vector<Known> known;
    // Under publishMutex, which is taken before the mutex: the newest state and how many there have been.
    mutable std::mutex publishMutex;
    std::string published;
    std::uint64_t sequence = 0;
};

} // namespace web_gateway
