// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace tdlua::media {
using Clock = std::chrono::steady_clock;

enum class Kind { Audio, Video };
enum class Direction { Source, Sink };
enum class Context { File, Fifo, Callback };
enum class Policy { Sequential, Live, Integrity };
enum class State { Idle, Active, Eof, Failed, Closed };

struct Format {
    Kind kind = Kind::Audio;
    unsigned width = 0, height = 0, fps = 30;
    std::size_t unit = 960;
    std::chrono::nanoseconds offset(std::uint64_t units) const;
    bool accepts(std::size_t bytes) const;
    bool operator==(const Format &other) const;
    static Format audio();
    static Format video(unsigned width, unsigned height, unsigned fps);
};

struct Options {
    Format format;
    Direction direction = Direction::Source;
    Context context = Context::Callback;
    Policy policy = Policy::Live;
    std::string path;
    bool loop = false, follow_symlinks = false, fixed = false, dynamic_video = false;
    unsigned target = 0;
    unsigned capacity = 0;
};

class Budget {
public:
    explicit Budget(std::size_t limit, std::shared_ptr<Budget> parent = {},
                    std::function<void()> wake = {});
    bool reserve(std::size_t bytes) noexcept;
    void release(std::size_t bytes) noexcept;
    std::size_t used() const noexcept { return used_.load(std::memory_order_relaxed); }
    void watchRelease() noexcept { watch_release_ = true; }

private:
    const std::size_t limit_;
    const std::shared_ptr<Budget> parent_;
    const std::function<void()> wake_;
    std::atomic<std::size_t> used_{0};
    std::atomic<bool> watch_release_{false};
};

struct Frame {
    std::shared_ptr<Budget> credit;
    std::vector<std::uint8_t> data;
    std::size_t bytes = 0;
    std::size_t charged = 0;
    std::uint64_t sequence = 0;
    std::optional<Format> video_format;
    unsigned rotation = 0;
    Clock::time_point timestamp;
    Clock::time_point enqueued;
    ~Frame();
};
using FramePtr = std::shared_ptr<Frame>;
FramePtr allocate(const std::shared_ptr<Budget> &budget, std::size_t bytes);
std::shared_ptr<Budget> clientBudget();

struct Stats {
    std::uint64_t accepted = 0, consumed = 0, drops = 0, dropped_bytes = 0;
    std::uint64_t underruns = 0, contention = 0, partial = 0, discontinuities = 0;
    std::size_t queued = 0, bytes = 0, peak = 0;
    unsigned target = 0;
    bool callback_pending = false;
    std::uint64_t service_us = 0;
};

class Endpoint final {
public:
    explicit Endpoint(Options options);
    const Options options;
    bool acquire(const std::shared_ptr<Budget> &budget);
    void close();
    State state() const;
    std::string error() const;
    Stats stats() const;
    void fail(const char *error);
    void eof();
    bool canProduce() const;
    FramePtr reserve(std::size_t bytes, bool realtime = false);
    FramePtr reserveVideo(const Format &format, unsigned rotation);
    bool push(FramePtr frame, bool realtime = false);
    FramePtr pull(bool realtime = false);
    void underrun() noexcept;
    void noteAttachmentContention(std::uint32_t count) noexcept;
    bool deliverable(Clock::time_point now) const;
    bool beginCallback(Clock::time_point now);
    void finishCallback(bool wait, Clock::time_point now);
    void notePartial();
    void disconnect();
    void observeState(bool enabled) noexcept { watch_state_ = enabled; }
    void observeStats(bool enabled) noexcept { watch_stats_ = enabled; }
    bool hasNotice(Clock::time_point now);

private:
    friend class Session;
    friend class Track;
    void failLocked(const char *error);
    void noteIngressLoss(std::size_t bytes) noexcept;
    void settleIngressLoss();
    bool wantsDataLocked() const;
    bool deliverableLocked(Clock::time_point now) const;
    void adaptiveLocked(Clock::time_point now);
    mutable std::mutex mutex_;
    std::shared_ptr<Budget> budget_;
    std::vector<FramePtr> frames_;
    State state_ = State::Idle;
    const char *error_ = nullptr;
    Stats stats_;
    std::atomic<std::uint64_t> lost_lock_{0}, underruns_{0};
    std::atomic<std::uint64_t> rejected_{0}, rejected_bytes_{0};
    std::atomic<bool> failed_ingress_{false}, format_mismatch_{false}, attachment_failed_{false};
    std::uint64_t sequence_ = 0, last_consumed_ = 0;
    std::uint64_t units_ = 0;
    Clock::time_point last_completed_{};
    unsigned stable_ = 0;
    std::atomic<bool> watch_state_{false}, watch_stats_{false};
    State observed_state_ = State::Idle;
    std::uint64_t observed_loss_ = 0;
    Clock::time_point last_notice_{};
    Clock::time_point retry_{}, begun_{}, demand_since_{}, origin_{};
};

class Track final {
public:
    Track(Format format, Direction direction, std::function<void()> wake = {});
    ~Track();
    const Format format;
    const Direction direction;
    bool attach(const std::shared_ptr<Endpoint> &next, const std::shared_ptr<Budget> &budget);
    std::shared_ptr<Endpoint> endpoint() const;
    struct Access {
        enum class Status { Attached, Absent, Contended };
        Status status;
        std::shared_ptr<Endpoint> value;
    };
    Access tryEndpoint() const;
    void settleContention();
    std::uint64_t attachmentContention() const noexcept { return attachment_contention_.load(); }
    void close();
    void retainAdapter();
    void releaseAdapter() noexcept;
    bool drained() const;
    void observeVideoFormat(const Format &format, unsigned rotation) noexcept;
    std::uint64_t observedFrames() const noexcept { return observed_frames_.load(); }
    std::pair<Format, unsigned> observedFormat() const;
private:
#ifdef TDLUA_TESTING
    friend struct TrackTestProbe;
#endif
    std::atomic<std::uint64_t> observed_video_{0}, observed_frames_{0};
    mutable std::atomic<std::uint64_t> attachment_contention_{0}, missed_{0};
    const std::function<void()> wake_;
    mutable std::mutex mutex_;
    unsigned adapters_ = 0;
    bool closed_ = false;
    std::shared_ptr<Budget> budget_;
    std::shared_ptr<Endpoint> endpoint_;
};

struct Pair {
    std::shared_ptr<Track> tx, rx;
};

// Owns endpoint I/O. Only the test adapter enables the local transport.
// Engine-facing tracks are fed and drained by the caller's media clock.
class Session final : public std::enable_shared_from_this<Session> {
public:
    enum class Driver { Engine, LocalLoop };
    Session(std::shared_ptr<Budget> budget, std::function<void()> wake,
            Driver driver = Driver::Engine);
    ~Session();
    std::shared_ptr<Budget> budget() const { return budget_; }
    Pair add(Format format);
    std::shared_ptr<Track> add(Format format, Direction direction);
    std::vector<Pair> tracks() const;
    bool retire(const std::shared_ptr<Track> &track);
    bool start();
    void stop() noexcept;
    bool stopping() const noexcept { return stop_.load(); }
    bool drained() const;

private:
    void run();
    const std::shared_ptr<Budget> budget_;
    const std::function<void()> wake_;
    const Driver driver_;
    mutable std::mutex mutex_;
    std::vector<Pair> tracks_;
    std::vector<std::shared_ptr<Track>> retired_;
    std::atomic<bool> stop_{false}, drained_{true};
    bool started_ = false;
};

const char *stateName(State state);
bool nativeSmoke();
} // namespace tdlua::media
