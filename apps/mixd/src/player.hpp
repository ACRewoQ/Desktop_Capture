#pragma once

// BGM players (docs/spec/protocol.md 5.12): four song queues, each played by its own decoding thread
// into a ring of about 10 s of 48 kHz stereo audio, which the audio thread reads without waiting.
// Tracks whose input kind is "player" mix one player's output.
//
// Songs are local files or server locations ("server:music/..."). Server files are read with Range
// requests into memory only (no cache on the disk). WAV / FLAC / MP3 are decoded everywhere, Ogg
// Vorbis from memory (up to 64 MB), and on Windows Media Foundation reads the rest (AAC / M4A / ALAC /
// WMA ...) through the same byte reader.

#include "plan.hpp"

#include "dc/clocksync/audio_fifo.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace dc::mixd {

class MediaServerLink;

inline constexpr int kPlayers = 4;
inline constexpr int kPlayerQueueMax = 1000;
inline constexpr std::size_t kPlayerRingFrames = std::size_t{1} << 19; // ~10.9 s at 48 kHz
inline constexpr std::size_t kPlayerStartFrames = 3 * 48000;           // start after 3 s are buffered

// The half the audio thread sees. One per player, shared by the mix plans.
class PlayerOutput {
public:
    PlayerOutput();

    // Audio thread, once per block: the next frames into the bus (silence while stopped, paused or
    // starved). Fades 5 ms in and out.
    void render(int frames);
    const float* bus(int channel) const { return bus_[static_cast<std::size_t>(channel)].data(); }

    // Decoder thread.
    clocksync::AudioFifo& fifo() { return fifo_; }
    void setRunning(bool run) { run_.store(run, std::memory_order_release); }
    // The queue ran out: an empty ring is the end, not a dropout.
    void setDraining(bool d) { draining_.store(d, std::memory_order_relaxed); }
    bool running() const { return run_.load(std::memory_order_acquire); }
    // Drops what is buffered (after fading out). Waits for the audio thread up to timeout; false if it
    // did not answer (the engine is not running), then nothing was dropped.
    bool flush(std::chrono::milliseconds timeout);
    std::uint64_t underruns() const { return underruns_.load(std::memory_order_relaxed); }
    // Frames the audio thread took from the ring since the start (position of what is heard).
    std::uint64_t consumed() const { return fifo_.read(); }

private:
    clocksync::AudioFifo fifo_;
    std::atomic<bool> run_{false};
    std::atomic<bool> draining_{false};
    std::atomic<std::uint32_t> flushRequest_{0};
    std::atomic<std::uint32_t> flushDone_{0};
    std::atomic<std::uint64_t> underruns_{0};
    float gain_ = 0; // audio thread
    std::array<float, kMaxBlockFrames * 2> scratch_{};
    std::array<std::array<float, kMaxBlockFrames>, 2> bus_{};
};

using PlayerOutputs = std::array<std::shared_ptr<PlayerOutput>, kPlayers>;

class Player {
public:
    enum class Repeat { Off, One, All };
    struct Item {
        std::string location; // local path or server:<root>/<path>
        std::string title;
        std::string artist;
        std::int64_t durationMs = 0; // from the listing, 0 = unknown
    };
    struct Status {
        std::string state = "stopped"; // stopped / buffering / playing / paused / waiting / error
        int index = 0;                 // 1-based song in the queue, 0 = none
        std::int64_t positionMs = 0;
        std::int64_t durationMs = 0;
        std::string title;
        std::string artist;
        std::string error;
        std::uint64_t underruns = 0;
        bool operator==(const Status&) const = default;
    };

    // onChange: called on the decoder thread when the status changed in more than its position.
    Player(int number, std::shared_ptr<PlayerOutput> out, MediaServerLink* link, std::function<void()> onChange);
    ~Player();
    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;

    // Control thread.
    void setQueue(std::vector<Item> items); // keeps playing the current song when it is still in the queue
    void setRepeat(Repeat r);
    void setShuffle(bool on);
    void play(int index = 0); // 1-based; 0 = resume, or start from the current / first song
    void pause();
    void stop();
    void next();
    void prev();
    void seek(std::int64_t ms);

    Status status() const;
    const std::shared_ptr<PlayerOutput>& output() const { return out_; }

    // JSON <-> queue (/player/#/queue). Bad entries are skipped; false when the text is not a list.
    static bool parseQueue(const std::string& json, std::vector<Item>& out);
    static std::string queueJson(const std::vector<Item>& items);

private:
    struct Command {
        enum class Type { Play, Pause, Stop, Next, Prev, Seek, Queue } type;
        std::int64_t value = 0;
        std::shared_ptr<std::vector<Item>> items; // Queue: the new queue
    };
    struct Segment {
        std::uint64_t ringStart; // fifo frame where this song's audio starts
        int index;               // 0-based queue position
        std::uint64_t startMs;   // where in the song that audio starts
        std::int64_t durationMs; // of the song, 0 = unknown
    };
    class Track;

    void run();
    void handle(const Command& c);
    bool openTrack(int index, std::int64_t startMs);
    void closeTrack();
    bool decodeSome();
    void skipFailed(int from);
    int nextIndex(int from, bool userAction) const;
    int prevIndex(int from) const;
    void reshuffle();
    void flushOutput();
    void setState(const std::string& state, const std::string& error = {});
    void notify();

    const int number_;
    std::shared_ptr<PlayerOutput> out_;
    MediaServerLink* link_;
    std::function<void()> onChange_;

    mutable std::mutex mutex_; // queue, commands, status fields
    std::condition_variable cv_;
    std::deque<Command> commands_;
    std::vector<Item> queue_;
    Repeat repeat_ = Repeat::Off;
    bool shuffle_ = false;
    std::vector<int> order_; // shuffle order (queue positions)
    std::mt19937 rng_{std::random_device{}()};
    std::deque<Segment> segments_;
    std::string state_ = "stopped";
    std::string error_;
    int current_ = -1;     // 0-based song being decoded (-1 = none)
    bool wantPlay_ = false; // the user pressed play (not pause / stop)
    bool ended_ = false;    // the queue ran out: stop once the ring drains
    std::int64_t currentDurationMs_ = 0;
    std::string failedSongError_;
    Status lastNotified_;

    // decoder thread only
    bool waiting_ = false;          // the media client is not usable; retry current_ at waitStartMs_
    std::int64_t waitStartMs_ = 0;
    std::vector<float> chunk_;

    std::unique_ptr<Track> track_; // decoder thread only
    std::atomic<bool> stop_{false};
    std::atomic<bool> cancel_{false}; // aborts a network read when a command arrives
    std::thread thread_;
};

} // namespace dc::mixd
