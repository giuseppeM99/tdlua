// SPDX-License-Identifier: BSD-3-Clause
#include "tdlua/media/runtime.h"
#include "file_io.h"

#include <algorithm>
#include <array>
#include <map>
#include <stdexcept>
#include <thread>
#include <signal.h>

namespace tdlua::media {
using namespace std::chrono_literals;
namespace {
Options checked(Options options)
{
    const bool audio = options.format.kind == Kind::Audio;
    if (!options.capacity) options.capacity = audio ? 32 : 4;
    if (options.capacity > (audio ? 100u : 12u))
        throw std::invalid_argument("media: capacity outside supported range");
    if (!options.target) options.target = audio ? 12 : 2;
    options.target = std::min(options.target, options.capacity);
    return options;
}
std::atomic<unsigned> workers{0};
}

Format Format::audio() { return {}; }

Format Format::video(unsigned width, unsigned height, unsigned fps)
{
    if (!width || !height || width > 4096 || height > 2160 ||
        width % 2 || height % 2 || !fps || fps > 60)
        throw std::invalid_argument("media: invalid packed I420 layout or frame rate");
    return {Kind::Video, width, height, fps, std::size_t(width) * height * 3 / 2};
}

std::chrono::nanoseconds Format::offset(std::uint64_t units) const
{
    const auto rate = kind == Kind::Audio ? 100u : fps;
    return std::chrono::seconds(units / rate) +
        std::chrono::nanoseconds((units % rate) * 1000000000ull / rate);
}

bool Format::accepts(std::size_t bytes) const
{
    return kind == Kind::Audio ? bytes && bytes <= unit && bytes % 2 == 0 : bytes == unit;
}

bool Format::operator==(const Format &other) const
{
    return kind == other.kind && width == other.width && height == other.height &&
           fps == other.fps && unit == other.unit;
}

Budget::Budget(std::size_t limit, std::shared_ptr<Budget> parent, std::function<void()> wake)
    : limit_(limit), parent_(std::move(parent)), wake_(std::move(wake)) {}

bool Budget::reserve(std::size_t bytes) noexcept
{
    if (parent_ && !parent_->reserve(bytes)) return false;
    auto current = used_.load(std::memory_order_relaxed);
    while (bytes <= limit_ - current) {
        if (used_.compare_exchange_weak(current, current + bytes, std::memory_order_relaxed))
            return true;
    }
    if (parent_) parent_->release(bytes);
    return false;
}

void Budget::release(std::size_t bytes) noexcept
{
    const bool empty = used_.fetch_sub(bytes, std::memory_order_relaxed) == bytes;
    if (parent_) parent_->release(bytes);
    if (empty && watch_release_ && wake_) wake_();
}

std::shared_ptr<Budget> clientBudget()
{
    static const auto process = std::make_shared<Budget>(192 * 1024 * 1024);
    return std::make_shared<Budget>(64 * 1024 * 1024, process);
}

Frame::~Frame()
{
    // The buffer is freed before its credit can be reused by other producers.
    std::vector<std::uint8_t>().swap(data);
    if (credit) credit->release(charged);
}

FramePtr allocate(const std::shared_ptr<Budget> &budget, std::size_t bytes)
{
    if (!budget || !bytes || bytes > SIZE_MAX - sizeof(Frame) ||
        !budget->reserve(bytes + sizeof(Frame))) return {};
    FramePtr frame;
    try {
        frame = std::make_shared<Frame>();
    } catch (...) {
        budget->release(bytes + sizeof(Frame));
        return {};
    }
    frame->credit = budget;
    frame->charged = bytes + sizeof(Frame);
    try {
        frame->data.resize(bytes);
    } catch (...) { return {}; }
    return frame;
}

Endpoint::Endpoint(Options options) : options(checked(std::move(options))) { stats_.target = this->options.target; }

bool Endpoint::acquire(const std::shared_ptr<Budget> &budget)
{
    std::lock_guard lock(mutex_);
    if (state_ != State::Idle) return false;
    frames_.reserve(options.capacity);
    budget_ = std::make_shared<Budget>(
        (options.capacity + 3) * ((options.dynamic_video ? Format::video(4096, 2160, 30).unit
                                                        : options.format.unit) + sizeof(Frame)), budget);
    state_ = State::Active;
    demand_since_ = origin_ = Clock::now();
    return true;
}

void Endpoint::close()
{
    std::lock_guard lock(mutex_);
    if (state_ == State::Closed) return;
    if (state_ != State::Failed && state_ != State::Eof) state_ = State::Closed;
    frames_.clear();
}

State Endpoint::state() const { std::lock_guard lock(mutex_); return state_; }
std::string Endpoint::error() const { std::lock_guard lock(mutex_); return error_ ? error_ : ""; }
Stats Endpoint::stats() const
{
    std::lock_guard lock(mutex_);
    auto copy = stats_;
    copy.queued = frames_.size();
    copy.bytes = budget_ ? budget_->used() : 0;
    copy.underruns = underruns_.load();
    copy.contention = lost_lock_.load();
    copy.drops += rejected_.load();
    copy.dropped_bytes += rejected_bytes_.load();
    return copy;
}

void Endpoint::failLocked(const char *error)
{
    if (state_ != State::Active) return;
    error_ = error;
    frames_.clear();
    state_ = State::Failed;
}

void Endpoint::fail(const char *error)
{
    std::lock_guard lock(mutex_);
    failLocked(error);
}

void Endpoint::eof()
{
    std::lock_guard lock(mutex_);
    if (state_ == State::Active) state_ = State::Eof;
}

bool Endpoint::wantsDataLocked() const { return state_ == State::Active && frames_.size() < stats_.target; }

bool Endpoint::canProduce() const
{
    std::lock_guard lock(mutex_);
    return wantsDataLocked();
}

void Endpoint::noteIngressLoss(std::size_t bytes) noexcept
{
    if (options.policy != Policy::Live) failed_ingress_ = true;
    ++rejected_;
    rejected_bytes_.fetch_add(bytes);
}

void Endpoint::settleIngressLoss()
{
    if (format_mismatch_.exchange(false)) fail("incompatible_video_format");
    if (attachment_failed_.exchange(false)) fail("attachment_contention");
    if (failed_ingress_.exchange(false)) fail("overflow");
}

FramePtr Endpoint::reserve(std::size_t bytes, bool realtime)
{
    std::shared_ptr<Budget> budget;
    {
        std::unique_lock lock(mutex_, std::defer_lock);
        if (!realtime) lock.lock();
        if (realtime && !lock.try_lock()) {
            ++lost_lock_;
            if (options.direction == Direction::Sink) noteIngressLoss(bytes);
            return {};
        }
        if (state_ != State::Active || failed_ingress_ || format_mismatch_ || attachment_failed_ ||
            bytes > (options.dynamic_video ? Format::video(4096, 2160, 30).unit : options.format.unit)) return {};
        budget = budget_;
    }
    auto frame = allocate(budget, bytes);
    if (!frame && options.direction == Direction::Sink &&
        (realtime || options.policy != Policy::Sequential)) {
        noteIngressLoss(bytes);
        if (!realtime) settleIngressLoss();
    }
    return frame;
}

FramePtr Endpoint::reserveVideo(const Format &format, unsigned rotation)
{
    if (!options.dynamic_video && (format.width != options.format.width ||
        format.height != options.format.height || rotation != 0)) {
        format_mismatch_ = true;
        return {};
    }
    auto frame = reserve(format.unit, true);
    if (frame) {
        frame->video_format = format;
        frame->rotation = rotation;
    }
    return frame;
}

bool Endpoint::push(FramePtr frame, bool realtime)
{
    std::unique_lock lock(mutex_, std::defer_lock);
    if (!realtime) lock.lock();
    if (realtime && !lock.try_lock()) {
        ++lost_lock_;
        if (frame && options.direction == Direction::Sink) noteIngressLoss(frame->bytes);
        return false;
    }
    if (!frame || state_ != State::Active || failed_ingress_ || attachment_failed_ || frame->credit != budget_ ||
        frame->bytes > frame->data.size() ||
        !(options.dynamic_video && frame->video_format ? *frame->video_format
                                                      : options.format).accepts(frame->bytes)) return false;
    if (!frame->sequence) {
        frame->sequence = ++sequence_;
        if (frame->timestamp == Clock::time_point{})
            frame->timestamp = origin_ + (options.format.kind == Kind::Audio
                ? std::chrono::seconds(units_ / 48000) +
                    std::chrono::nanoseconds((units_ % 48000) * 1000000000ull / 48000)
                : options.format.offset(frame->sequence - 1));
        if (options.format.kind == Kind::Audio) units_ += frame->bytes / 2;
    }
    if (frames_.size() == options.capacity) {
        if (options.policy == Policy::Sequential && !realtime) return false;
        if (options.policy != Policy::Live) {
            ++stats_.drops;
            stats_.dropped_bytes += frame->bytes;
            failLocked("overflow");
            return false;
        }
        ++stats_.drops;
        stats_.dropped_bytes += frames_.front()->bytes;
        frames_.erase(frames_.begin());
    }
    frame->enqueued = Clock::now();
    frames_.push_back(std::move(frame));
    ++stats_.accepted;
    stats_.peak = std::max(stats_.peak, frames_.size());
    return true;
}

FramePtr Endpoint::pull(bool realtime)
{
    std::unique_lock lock(mutex_, std::defer_lock);
    if (!realtime) lock.lock();
    if (realtime && !lock.try_lock()) { ++lost_lock_; return {}; }
    if (frames_.empty()) return {};
    auto frame = std::move(frames_.front());
    frames_.erase(frames_.begin());
    ++stats_.consumed;
    if (last_consumed_ && frame->sequence != last_consumed_ + 1) ++stats_.discontinuities;
    last_consumed_ = frame->sequence;
    if (frames_.size() + 1 == stats_.target) demand_since_ = Clock::now();
    return frame;
}

void Endpoint::underrun() noexcept { ++underruns_; }

void Endpoint::noteAttachmentContention(std::uint32_t count) noexcept
{
    if (!count) return;
    lost_lock_.fetch_add(count);
    if (options.direction == Direction::Sink) {
        rejected_.fetch_add(count);
        if (options.policy != Policy::Live) attachment_failed_ = true;
    }
}

bool Endpoint::deliverableLocked(Clock::time_point now) const
{
    if (options.context != Context::Callback || stats_.callback_pending ||
        state_ != State::Active || now < retry_) return false;
    return options.direction == Direction::Source ? wantsDataLocked() : !frames_.empty();
}

bool Endpoint::deliverable(Clock::time_point now) const
{
    std::lock_guard lock(mutex_);
    return deliverableLocked(now);
}

bool Endpoint::beginCallback(Clock::time_point now)
{
    std::lock_guard lock(mutex_);
    if (!deliverableLocked(now)) return false;
    stats_.callback_pending = true;
    begun_ = now;
    return true;
}

void Endpoint::adaptiveLocked(Clock::time_point now)
{
    const auto since = std::max(demand_since_, last_completed_);
    const auto period = options.format.offset(1);
    const auto service = std::max(now - since, Clock::duration::zero());
    const unsigned ideal = std::min(options.capacity, 2u + unsigned(
        std::min<std::int64_t>(options.capacity, service / period)));
    if (ideal > stats_.target) {
        stats_.target = ideal;
        stable_ = 0;
    } else if (++stable_ >= 32) {
        if (stats_.target > std::max(options.target, ideal)) --stats_.target;
        stable_ = 0;
    }
}

void Endpoint::finishCallback(bool wait, Clock::time_point now)
{
    std::lock_guard lock(mutex_);
    if (!stats_.callback_pending) return;
    stats_.callback_pending = false;
    stats_.service_us = std::chrono::duration_cast<std::chrono::microseconds>(now - begun_).count();
    if (wait) retry_ = now + 20ms;
    if (!options.fixed && !wait && options.direction == Direction::Source) adaptiveLocked(now);
    last_completed_ = now;
}

void Endpoint::notePartial() { std::lock_guard lock(mutex_); ++stats_.partial; }
void Endpoint::disconnect()
{
    std::lock_guard lock(mutex_);
    if (state_ != State::Active) return;
    if (options.direction == Direction::Sink) frames_.clear();
    error_ = "fifo_disconnected";
    state_ = State::Failed;
}

bool Endpoint::hasNotice(Clock::time_point now)
{
    if (!watch_state_ && !watch_stats_) return false;
    std::lock_guard lock(mutex_);
    bool notify = false;
    if (watch_state_ && observed_state_ != state_) {
        observed_state_ = state_;
        notify = true;
    }
    if (watch_stats_ && now - last_notice_ >= 100ms) {
        const auto loss = stats_.drops + stats_.discontinuities + rejected_.load() +
            underruns_.load() + lost_lock_.load();
        if (loss != observed_loss_) {
            observed_loss_ = loss;
            last_notice_ = now;
            notify = true;
        }
    }
    return notify;
}

Track::Track(Format format, Direction direction, std::function<void()> wake)
    : format(format), direction(direction), wake_(std::move(wake)) {}
Track::~Track() { close(); }

bool Track::attach(const std::shared_ptr<Endpoint> &next, const std::shared_ptr<Budget> &budget)
{
    std::shared_ptr<Endpoint> retired;
    {
        std::lock_guard lock(mutex_);
        if (closed_) return false;
        if (next) {
            if (next->options.direction != direction || (next->options.format != format &&
                !(direction == Direction::Sink && format.kind == Kind::Video &&
                  next->options.format.kind == Kind::Video))) return false;
            if (!budget_) budget_ = std::make_shared<Budget>(32 * 1024 * 1024, budget, wake_);
            if (!next->acquire(budget_)) return false;
        }
        const auto token = missed_.load() & 0xffffffff00000000ULL;
        const auto previous = missed_.exchange(token + (1ULL << 32));
        retired = std::move(endpoint_);
        if (retired) retired->noteAttachmentContention(std::uint32_t(previous));
        endpoint_ = next;
    }
    if (retired) {
        retired->settleIngressLoss();
        retired->close();
    }
    return true;
}

std::shared_ptr<Endpoint> Track::endpoint() const { std::lock_guard lock(mutex_); return endpoint_; }
Track::Access Track::tryEndpoint() const
{
    auto observed = missed_.load();
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (lock) return {endpoint_ ? Access::Status::Attached : Access::Status::Absent, endpoint_};
    ++attachment_contention_;
    const auto token = observed >> 32;
    while ((observed >> 32) == token && std::uint32_t(observed) != UINT32_MAX &&
           !missed_.compare_exchange_weak(observed, observed + 1)) {}
    return {Access::Status::Contended, {}};
}

void Track::settleContention()
{
    if (!std::uint32_t(missed_.load())) return;
    std::lock_guard lock(mutex_);
    const auto token = missed_.load() & 0xffffffff00000000ULL;
    const auto count = std::uint32_t(missed_.exchange(token));
    if (endpoint_) endpoint_->noteAttachmentContention(count);
}

void Track::close()
{
    std::shared_ptr<Endpoint> retired;
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
        if (budget_) budget_->watchRelease();
        const auto token = missed_.load() & 0xffffffff00000000ULL;
        const auto previous = missed_.exchange(token + (1ULL << 32));
        retired = std::move(endpoint_);
        if (retired) retired->noteAttachmentContention(std::uint32_t(previous));
    }
    if (retired) {
        retired->settleIngressLoss();
        retired->close();
    }
}

void Track::observeVideoFormat(const Format &format, unsigned rotation) noexcept
{
    const std::uint64_t packed = std::uint64_t(format.width) << 32 |
        std::uint64_t(format.height) << 16 | rotation;
    ++observed_frames_;
    if (observed_video_.exchange(packed) != packed && wake_) wake_();
}

std::pair<Format, unsigned> Track::observedFormat() const
{
    const auto packed = observed_video_.load();
    if (!packed) return {format, 0};
    return {Format::video(unsigned(packed >> 32), unsigned((packed >> 16) & 0xffff), format.fps),
            unsigned(packed & 0xffff)};
}

void Track::retainAdapter()
{
    std::lock_guard lock(mutex_);
    if (closed_) throw std::runtime_error("media: track already closed");
    ++adapters_;
}

void Track::releaseAdapter() noexcept
{
    bool notify;
    {
        std::lock_guard lock(mutex_);
        notify = --adapters_ == 0 && closed_;
    }
    if (notify && wake_) wake_();
}

bool Track::drained() const
{
    std::lock_guard lock(mutex_);
    return closed_ && adapters_ == 0 && (!budget_ || budget_->used() == 0);
}

Session::Session(std::shared_ptr<Budget> budget, std::function<void()> wake, Driver driver)
    : budget_(std::move(budget)), wake_(std::move(wake)), driver_(driver) {}
Session::~Session() { stop(); }

Pair Session::add(Format format)
{
    std::lock_guard lock(mutex_);
    if (stop_ || started_ || tracks_.size() == 8 || driver_ != Driver::LocalLoop)
        throw std::runtime_error("media: cannot add local track pair");
    Pair pair{std::make_shared<Track>(format, Direction::Source, wake_),
              std::make_shared<Track>(format, Direction::Sink, wake_)};
    tracks_.push_back(pair);
    return pair;
}
std::shared_ptr<Track> Session::add(Format format, Direction direction)
{
    std::lock_guard lock(mutex_);
    std::erase_if(retired_, [](const auto &track) { return track->drained(); });
    if (stop_ || tracks_.size() + retired_.size() >= 128 || driver_ != Driver::Engine)
        throw std::runtime_error("media: cannot add engine track");
    auto track = std::make_shared<Track>(format, direction, wake_);
    Pair pair;
    if (direction == Direction::Source) pair.tx = track;
    else pair.rx = track;
    tracks_.push_back(std::move(pair));
    return track;
}
std::vector<Pair> Session::tracks() const { std::lock_guard lock(mutex_); return tracks_; }

bool Session::retire(const std::shared_ptr<Track> &track)
{
    if (!track || driver_ != Driver::Engine) return false;
    {
        std::lock_guard lock(mutex_);
        const auto item = std::find_if(tracks_.begin(), tracks_.end(), [&](const Pair &pair) {
            return pair.tx == track || pair.rx == track;
        });
        if (item == tracks_.end()) return false;
        retired_.push_back(track);
        track->close();
        tracks_.erase(item);
    }
    if (wake_) wake_();
    return true;
}

bool Session::start()
{
    std::lock_guard lock(mutex_);
    if (stop_ || started_ || tracks_.empty()) return false;
    unsigned count = workers.load();
    do {
        if (count >= 32) return false;
    } while (!workers.compare_exchange_weak(count, count + 1));
    started_ = true;
    drained_ = false;
    try {
        auto self = shared_from_this();
        std::thread([self] {
            try { self->run(); } catch (...) { self->stop(); }
            self->drained_ = true;
            --workers;
            if (self->wake_) self->wake_();
        }).detach();
    } catch (...) {
        --workers;
        drained_ = true;
        started_ = false;
        throw;
    }
    return true;
}

void Session::stop() noexcept
{
    if (stop_.exchange(true)) return;
    std::lock_guard lock(mutex_);
    for (const auto &pair : tracks_) {
        if (pair.tx) pair.tx->close();
        if (pair.rx) pair.rx->close();
    }
}

bool Session::drained() const
{
    if (!drained_) return false;
    std::lock_guard lock(mutex_);
    return std::all_of(retired_.begin(), retired_.end(), [](const auto &track) { return track->drained(); }) &&
        std::all_of(tracks_.begin(), tracks_.end(), [](const Pair &track) {
        return (!track.tx || track.tx->drained()) && (!track.rx || track.rx->drained());
    });
}

void Session::run()
{
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &blocked, nullptr);
    struct Lane {
        FileIo tx, rx;
        std::uint64_t tick = 0;
        FramePtr pending;
        std::shared_ptr<Endpoint> source, sink;
        std::shared_ptr<Track> track;
    };
    std::map<const Track *, Lane> lanes;
    const auto origin = Clock::now();
    auto turn = origin;
    while (!stop_) {
        const auto now = Clock::now();
        bool wake = false;
        const auto pairs = tracks();
        auto laneKey = [](const Pair &pair) { return pair.tx ? pair.tx.get() : pair.rx.get(); };
        std::erase_if(lanes, [&](const auto &entry) {
            return std::none_of(pairs.begin(), pairs.end(), [&](const Pair &pair) {
                return laneKey(pair) == entry.first;
            });
        });
        for (const auto &pair : pairs) {
            auto &lane = lanes[laneKey(pair)];
            if (pair.tx) pair.tx->settleContention();
            if (pair.rx) pair.rx->settleContention();
            lane.track = pair.tx ? pair.tx : pair.rx;
            auto tx = pair.tx ? pair.tx->endpoint() : nullptr;
            auto rx = pair.rx ? pair.rx->endpoint() : nullptr;
            if (tx != lane.source || rx != lane.sink) {
                lane.pending.reset();
                lane.source = tx;
                lane.sink = rx;
            }
            lane.tx.update(tx);
            if (rx) rx->settleIngressLoss();
            lane.rx.update(rx);
            lane.tx.read();
            if (driver_ == Driver::LocalLoop && now >= origin + pair.tx->format.offset(lane.tick)) {
                if (!lane.pending || !rx || rx->options.policy != Policy::Sequential) {
                    lane.pending = tx ? tx->pull() : nullptr;
                    if (tx && !lane.pending && tx->state() == State::Active) tx->underrun();
                }
                // Absolute pacing. Missed intervals do not cause catch-up bursts.
                const auto rate = pair.tx->format.kind == Kind::Audio ? 100 : pair.tx->format.fps;
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - origin);
                lane.tick = std::max(lane.tick + 1,
                    std::uint64_t(ns.count() * rate / 1000000000 + 1));
            }
            if (lane.pending && rx && rx->state() != State::Active) lane.pending.reset();
            if (lane.pending && rx) {
                auto copy = rx->reserve(lane.pending->bytes);
                if (copy) {
                    copy->bytes = lane.pending->bytes;
                    copy->timestamp = lane.pending->timestamp;
                    copy->video_format = lane.pending->video_format;
                    copy->rotation = lane.pending->rotation;
                    copy->sequence = lane.pending->sequence;
                    std::copy_n(lane.pending->data.begin(), copy->bytes, copy->data.begin());
                    if (rx->push(copy)) lane.pending.reset();
                }
                if (rx->options.policy != Policy::Sequential) lane.pending.reset();
            }
            lane.rx.write();
            wake |= tx && (tx->deliverable(now) || tx->hasNotice(now));
            wake |= rx && (rx->deliverable(now) || rx->hasNotice(now));
        }
        if (wake && wake_) wake_();
        turn = std::max(turn + 4ms, Clock::now());
        std::this_thread::sleep_until(turn);
    }
}

const char *stateName(State state)
{
    switch (state) {
    case State::Idle: return "idle";
    case State::Active: return "active";
    case State::Eof: return "eof";
    case State::Failed: return "failed";
    case State::Closed: return "closed";
    }
    return "failed";
}
}
