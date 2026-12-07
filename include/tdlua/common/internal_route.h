// Copyright (c) 2018-2026 Giuseppe Marino
// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace tdlua {
namespace media { struct RtcUpdate; struct RtcRequest; }
namespace internal {

enum class Lane { Control, Crypto, Broadcast };
enum class UpdateKind { Authorization, Option, Call, GroupCall, CallSignal, GroupParticipant, GroupMembership };

// Small typed projection. A backend can read its own object without copying it
// into the public mailbox or serializing it for the other backend.
struct Update {
    UpdateKind kind = UpdateKind::Authorization;
    std::int64_t local_id = 0;
    std::string name;
    std::chrono::steady_clock::time_point backend_received;
    std::chrono::steady_clock::time_point received;
    std::chrono::steady_clock::time_point queued;
    std::chrono::steady_clock::time_point dispatched;
    std::shared_ptr<const media::RtcUpdate> rtc;
    // Releases receiver-side accounting when this update is consumed or discarded.
    std::shared_ptr<void> admission;
};

struct GetOption { std::string name; };
enum class ReplyKind { Error, Text, Integer, Boolean, Empty, Unsupported, Oversize, Ok, CallId, Group, GroupInfo, Bytes, StreamEdge };
struct Reply {
    ReplyKind kind = ReplyKind::Unsupported;
    std::int64_t number = 0;
    std::string text;
    std::shared_ptr<const media::RtcUpdate> rtc;
    std::uint64_t decode_us = 0;
};

enum class Outcome { Pending, Completed, Timeout, Revoked, Rejected, Ambiguous };

class Waiter final {
public:
    using Clock = std::chrono::steady_clock;
    Outcome waitUntil(Clock::time_point deadline)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!changed_.wait_until(lock, deadline, [this] { return state_ != Outcome::Pending; }))
            state_ = Outcome::Timeout;
        return state_;
    }

    void cancel() noexcept { finish(Outcome::Revoked); }

    Outcome outcome() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_;
    }

    Clock::time_point completedAt() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return completed_;
    }

    Reply reply() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return reply_;
    }

    Reply takeReply() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::move(reply_);
    }

private:
    friend class Route;
    bool finish(Outcome state, Reply reply = {}) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != Outcome::Pending) return false;
        reply_ = std::move(reply);
        state_ = state;
        completed_ = Clock::now();
        changed_.notify_all();
        return true;
    }

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    Outcome state_ = Outcome::Pending;
    mutable Reply reply_;
    Clock::time_point completed_;
};

struct Charge {
    std::size_t request_bytes;
    std::size_t reply_bytes;
};

struct Limits {
    Limits(std::size_t count = 0, std::size_t size = 0) : requests(count), bytes(size) {}
    std::size_t requests;
    std::size_t bytes;
};

class Budget final {
public:
    bool reserve(std::size_t bytes)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (used_.requests == capacity_.requests || bytes > capacity_.bytes - used_.bytes)
            return false;
        ++used_.requests;
        used_.bytes += bytes;
        return true;
    }

    void release(std::size_t bytes) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        --used_.requests;
        used_.bytes -= bytes;
    }

    Limits used() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return used_;
    }

    bool reserveExecutor()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (executors_ == 64) return false;
        ++executors_;
        return true;
    }

    void releaseExecutor() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        --executors_;
    }

private:
    mutable std::mutex mutex_;
    Limits used_;
    const Limits capacity_{256, 8 * 1024 * 1024};
    std::size_t executors_ = 0;
};

enum class LocalState { Open, Revoked, Overflow, Failed, TransportTerminal };

class Route final : public std::enable_shared_from_this<Route> {
public:
    // The address is the generation token. Queued and pending records
    // retain it, so revocation and address reuse cannot revive old work.
    class Scope final {
        friend class Route;
        explicit Scope(const std::shared_ptr<Route> &route) : route_(route) {}
        const std::weak_ptr<Route> route_;
        Limits in_flight_, peak_;
        std::uint64_t late_ = 0;
        bool revoked_ = false; // under Route::mutex_
    };
    using Resource = std::shared_ptr<Scope>;
    using Observer = std::function<void(const Update &)>;
    using Continuation = std::function<void(const Waiter &)>;

    struct Options {
        unsigned interests = 0;
        Observer observe;
        // Called before queue admission. A false result leaves public delivery untouched.
        std::function<bool(Update &)> accepts_update;
        // Optionally contain a rejected update to its resource. Returning
        // true means that the failure has been scheduled for that resource.
        std::function<bool(const Update &)> reject_update;
        // Receiver-side invalidation only. Runs outside the route lock.
        Observer invalidate_media;
        std::function<void(LocalState)> on_close;
        std::function<void()> on_settled;
        std::array<Limits, 3> lanes{{Limits(16, 128 * 1024), Limits(32, 512 * 1024),
                                    Limits(8, 2 * 1024 * 1024)}};
        std::size_t update_capacity = 32;
    };

    struct Status {
        LocalState state;
        Limits in_flight;
        std::size_t queued;
        bool drained;
        bool transport_terminal;
        std::size_t high_water;
        std::uint64_t coalesced;
    };

    static unsigned interest(UpdateKind kind) noexcept
    {
        return 1u << static_cast<unsigned>(kind);
    }

    Route(std::shared_ptr<Budget> budget, Options options,
          std::function<void()> ring)
        : budget_(std::move(budget)), options_(std::move(options)), ring_(std::move(ring))
    {
        if (options_.update_capacity > 256)
            throw std::invalid_argument("tdlua: native control queue limit");
    }

    // Called exactly once, before publication in the registry. The thread
    // owns the route until it has destroyed all queued callbacks. Close is
    // bounded even while a native callback is blocked.
    void start()
    {
        if (!budget_->reserveExecutor())
            throw std::runtime_error("tdlua: native control executor limit");
        auto self = shared_from_this();
        try {
            std::thread([self] {
                self->run();
                self->budget_->releaseExecutor();
            }).detach();
        } catch (...) {
            budget_->releaseExecutor();
            throw;
        }
    }

    Resource resource()
    {
        return Resource(new Scope(shared_from_this()));
    }

    bool wants(UpdateKind kind) const noexcept
    {
        return (options_.interests & interest(kind)) != 0;
    }

    bool needsReceive() const noexcept { return demand_.load(); }
    const std::shared_ptr<std::atomic<bool>> &ownerWork() const noexcept { return owner_work_; }

    Status status() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return {state_, in_flight_, work_.size(),
                state_ != LocalState::Open && pending_.empty() && worker_exited_,
                terminal_, high_water_, coalesced_};
    }

    std::shared_ptr<Waiter> admit(std::uint64_t id, const Resource &resource, Lane lane,
                                  std::size_t request_bytes, std::size_t max_reply,
                                  Continuation continuation)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto i = static_cast<std::size_t>(lane);
        if (!valid(resource) || i >= used_.size()) return {};
        const auto cap = options_.lanes[i];
        auto &used = used_[i];
        // Completed continuations retain their bounded slot until execution.
        if (used.requests >= cap.requests || used.bytes > cap.bytes ||
            request_bytes > cap.bytes - used.bytes ||
            max_reply > cap.bytes - used.bytes - request_bytes)
            return {};
        const auto bytes = request_bytes + max_reply;
        auto waiter = std::make_shared<Waiter>();
        Pending pending(resource, waiter, i, bytes, max_reply);
        if (continuation)
            pending.work.emplace_back(id, resource, waiter, std::move(continuation), i, bytes);
        if (!budget_->reserve(bytes)) return {};
        try {
            if (!pending_.emplace(id, std::move(pending)).second) {
                budget_->release(bytes);
                return {};
            }
        } catch (...) {
            budget_->release(bytes);
            throw;
        }
        ++used.requests;
        used.bytes += bytes;
        ++in_flight_.requests;
        in_flight_.bytes += bytes;
        ++resource->in_flight_.requests;
        resource->in_flight_.bytes += bytes;
        resource->peak_.requests = std::max(resource->peak_.requests, resource->in_flight_.requests);
        resource->peak_.bytes = std::max(resource->peak_.bytes, resource->in_flight_.bytes);
        return waiter;
    }

    struct ScopeUsage { Limits in_flight, peak; std::uint64_t late; };
    ScopeUsage usage(const Resource &resource) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return {resource->in_flight_, resource->peak_, resource->late_};
    }

    bool hasPending(const Resource &resource) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &entry : pending_)
            if (entry.second.resource == resource) return true;
        return false;
    }

    bool pending(std::uint64_t id) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = pending_.find(id);
        return it != pending_.end() && valid(it->second.resource);
    }

    // Only the receiver or a definite pre-send rejection can retire a request.
    // The adapter gets the size before it creates an owned Reply.
    bool replyLimit(std::uint64_t id, std::size_t &limit) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = pending_.find(id);
        if (it == pending_.end()) return false;
        limit = it->second.max_reply;
        return true;
    }

    void settle(std::uint64_t id, Outcome outcome, Reply reply = {}) noexcept
    {
        std::unique_lock<std::mutex> lock(mutex_);
        auto it = pending_.find(id);
        if (it == pending_.end()) return;
        auto &pending = it->second;
        const bool delivered = pending.waiter->finish(valid(pending.resource) ? outcome : Outcome::Revoked,
                                                       std::move(reply));
        if (!delivered && outcome == Outcome::Completed) ++pending.resource->late_;
        queueContinuation(pending);
        if (outcome == Outcome::Ambiguous) return;
        --in_flight_.requests;
        in_flight_.bytes -= pending.bytes;
        --pending.resource->in_flight_.requests;
        pending.resource->in_flight_.bytes -= pending.bytes;
        if (!pending.queued) release(pending.lane, pending.bytes);
        const bool ring = pending.lane != static_cast<std::size_t>(Lane::Crypto) || !valid(pending.resource);
        pending_.erase(it);
        refreshDemand();
        lock.unlock();
        if (ring && options_.on_settled) {
            try { options_.on_settled(); } catch (...) {}
        }
    }

    void revoke(const Resource &resource) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!valid(resource)) return;
        resource->revoked_ = true;
        for (auto it = timed_.begin(); it != timed_.end();) {
            if (it->second.resource == resource) it = timed_.erase(it);
            else ++it;
        }
        changed_.notify_one();
        for (auto &item : pending_)
            if (item.second.resource == resource)
                item.second.waiter->finish(Outcome::Revoked);
    }

    bool post(const Resource &resource, std::function<void()> callback)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!callback || !valid(resource) || updates_ == options_.update_capacity) return false;
        work_.emplace_back(resource, std::move(callback));
        ++updates_;
        high_water_ = (std::max)(high_water_, work_.size());
        changed_.notify_one();
        return true;
    }

    // One bounded deadline queue on the same actor. A deadline schedules
    // work but never terminalizes a transport request.
    bool postAt(const Resource &resource, Waiter::Clock::time_point deadline,
                std::function<void()> callback)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!callback || !valid(resource) || timed_.size() == 16) return false;
        timed_.emplace(deadline, Work(resource, std::move(callback)));
        changed_.notify_one();
        return true;
    }

    // Options are snapshots. Only an immediately preceding update for the
    // same option can be replaced. Losing a critical edge revokes the route.
    void publish(Update update) noexcept
    {
        if (options_.accepts_update) {
            try { if (!options_.accepts_update(update)) return; }
            catch (...) {} // Conservatively deliver if filtering cannot decide.
        }
        if (options_.invalidate_media) {
            try { options_.invalidate_media(update); }
            catch (...) { close(LocalState::Failed); return; }
        }
        bool signal = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != LocalState::Open) return;
            update.queued = Waiter::Clock::now();
            if (update.kind == UpdateKind::Option && !work_.empty()) {
                auto &last = work_.back();
                if (last.is_update && !last.command && last.update.kind == update.kind &&
                    last.update.name == update.name) {
                    last.update = std::move(update);
                    ++coalesced_;
                    return;
                }
            }
            if (updates_ < options_.update_capacity) {
                try {
                    work_.emplace_back(std::move(update));
                    ++updates_;
                    high_water_ = (std::max)(high_water_, work_.size());
                    changed_.notify_one();
                    return;
                } catch (...) {} // contained by the explicitly revoked route
            }
            // Handle an individually recoverable resource outside the lock.
        }
        if (options_.reject_update) {
            try { if (options_.reject_update(update)) return; }
            catch (...) {} // fall through to route failure
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            signal = closeLocked(LocalState::Overflow, false);
        }
        if (signal && ring_) ring_();
    }

    void close(LocalState reason, bool transport_terminal = false, bool notify_owner = true) noexcept
    {
        bool signal;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            signal = closeLocked(reason, transport_terminal);
        }
        if (signal && notify_owner && ring_) ring_();
    }

    // An owner-side single state slot. Register and snapshot linearize under
    // the same mutex. A replaced registration cannot take the new snapshot.
    std::uint64_t subscribe()
    {
        std::uint64_t id;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (next_registration_ == UINT64_MAX)
                throw std::overflow_error("tdlua: native observer generation exhausted");
            id = registration_ = ++next_registration_;
            owner_work_->store(true);
        }
        if (ring_) ring_();
        return id;
    }

    void unsubscribe(std::uint64_t id) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (registration_ != id) return;
        registration_ = 0;
        owner_work_->store(false);
    }

    bool take(std::uint64_t id, LocalState &state) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!id || id != registration_ || !owner_work_->exchange(false)) return false;
        state = state_;
        return true;
    }

private:
    struct Work {
        explicit Work(Update value) : is_update(true), update(std::move(value)) {}
        Work(Resource token, std::function<void()> callback)
            : is_update(true), resource(std::move(token)), command(std::move(callback)) {}
        Work(std::uint64_t id, Resource token, std::shared_ptr<Waiter> result,
             Continuation callback, std::size_t lane_index, std::size_t reserved)
            : is_update(false), resource(std::move(token)), waiter(std::move(result)),
              continuation(std::move(callback)), request_id(id), lane(lane_index),
              bytes(reserved) {}
        bool is_update;
        Update update;
        Resource resource;
        std::shared_ptr<Waiter> waiter;
        Continuation continuation;
        std::function<void()> command;
        std::uint64_t request_id = 0;
        std::size_t lane = 0, bytes = 0;

    };

    struct Pending {
        Pending(Resource token, std::shared_ptr<Waiter> result,
                std::size_t index, std::size_t reserved, std::size_t reply)
            : resource(std::move(token)), waiter(std::move(result)), lane(index),
              bytes(reserved), max_reply(reply) {}
        Resource resource;
        std::shared_ptr<Waiter> waiter;
        std::size_t lane, bytes, max_reply;
        std::list<Work> work;
        bool queued = false;
    };

    void queueContinuation(Pending &pending) noexcept
    {
        if (pending.work.empty()) return;
        pending.queued = true;
        work_.splice(work_.end(), pending.work);
        high_water_ = (std::max)(high_water_, work_.size());
        changed_.notify_one();
    }

    bool valid(const Resource &resource) const noexcept
    {
        return state_ == LocalState::Open && resource &&
            resource->route_.lock().get() == this && !resource->revoked_;
    }

    void release(std::size_t lane, std::size_t size) noexcept
    {
        --used_[lane].requests;
        used_[lane].bytes -= size;
        budget_->release(size);
    }

    void refreshDemand() noexcept
    {
        demand_.store(!terminal_ && (state_ == LocalState::Open || !pending_.empty()));
    }

    bool closeLocked(LocalState reason, bool terminal) noexcept
    {
        const bool changed = state_ == LocalState::Open;
        if (state_ == LocalState::Open) state_ = reason;
        timed_.clear();
        for (auto &item : pending_) {
            auto &pending = item.second;
            pending.waiter->finish(Outcome::Revoked);
            queueContinuation(pending);
        }
        if (terminal && !terminal_) {
            terminal_ = true;
            for (auto &item : pending_) {
                auto &record = item.second;
                --record.resource->in_flight_.requests;
                record.resource->in_flight_.bytes -= record.bytes;
                if (!record.queued) release(record.lane, record.bytes);
            }
            pending_.clear();
            in_flight_ = {};
        }
        refreshDemand();
        changed_.notify_all();
        if (!changed || !registration_) return false;
        owner_work_->store(true);
        return true;
    }

    void run() noexcept
    {
        auto observe = std::move(options_.observe);
        auto on_close = std::move(options_.on_close);
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            while (state_ == LocalState::Open && work_.empty()) {
                if (timed_.empty()) changed_.wait(lock);
                else {
                    const auto deadline = timed_.begin()->first;
                    if (deadline <= Waiter::Clock::now()) break;
                    changed_.wait_until(lock, deadline);
                }
            }
            if (work_.empty() && timed_.empty()) {
                const LocalState state = state_;
                lock.unlock();
                observe = {};
                try {
                    if (on_close) on_close(state);
                } catch (...) {
                    // A cleanup callback cannot undo the terminal transition.
                }
                on_close = {};
                lock.lock();
                worker_exited_ = true;
                return;
            }
            const bool timer = !timed_.empty() && timed_.begin()->first <= Waiter::Clock::now();
            Work work(timer ? std::move(timed_.begin()->second) : std::move(work_.front()));
            if (timer) timed_.erase(timed_.begin());
            else work_.pop_front();
            const bool update = work.is_update && !work.command;
            const bool deliver = state_ == LocalState::Open &&
                (update || valid(work.resource));
            if (work.is_update && !timer) --updates_;
            lock.unlock();
            if (deliver) {
                try {
                    if (work.command) work.command();
                    else if (update && observe) {
                        work.update.dispatched = Waiter::Clock::now();
                        observe(work.update);
                    }
                    if (work.continuation) {
                        const auto outcome = work.waiter->outcome();
                        if (outcome == Outcome::Completed || outcome == Outcome::Rejected ||
                            outcome == Outcome::Ambiguous)
                            work.continuation(*work.waiter);
                    }
                } catch (...) {
                    close(LocalState::Failed);
                }
            }
            work.continuation = {};
            work.command = {};
            // Admission cleanup may lock a controller; never run it under
            // the route mutex, including when an update was invalidated.
            work.update.admission.reset();
            lock.lock();
            if (!work.is_update) {
                // Transport and a scheduled continuation share one charge.
                // Whichever finishes last releases it.
                auto pending = pending_.find(work.request_id);
                if (pending == pending_.end()) release(work.lane, work.bytes);
                else pending->second.queued = false;
            }
        }
    }

    const std::shared_ptr<Budget> budget_;
    Options options_;
    const std::function<void()> ring_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::uint64_t, Pending> pending_;
    std::list<Work> work_;
    std::multimap<Waiter::Clock::time_point, Work> timed_;
    std::array<Limits, 3> used_;
    Limits in_flight_;
    std::size_t updates_ = 0, high_water_ = 0;
    std::uint64_t coalesced_ = 0, registration_ = 0, next_registration_ = 0;
    LocalState state_ = LocalState::Open;
    bool terminal_ = false, worker_exited_ = false;
    std::atomic<bool> demand_{true};
    const std::shared_ptr<std::atomic<bool>> owner_work_ =
        std::make_shared<std::atomic<bool>>(false);
};

// Owned by the client facade. Only its owner pump invokes the callback;
// backend threads publish state and never pin or invoke VM callbacks.
class OwnerObserver final {
public:
    using Callback = std::function<void(LocalState)>;

    OwnerObserver(std::shared_ptr<Route> route, Callback callback)
        : route_(std::move(route)), callback_(std::move(callback)), id_(route_->subscribe())
    {}
    ~OwnerObserver() { route_->unsubscribe(id_); }
    OwnerObserver(const OwnerObserver &) = delete;
    OwnerObserver &operator=(const OwnerObserver &) = delete;

    void dispatch()
    {
        LocalState state;
        if (route_->take(id_, state)) callback_(state);
    }

private:
    const std::shared_ptr<Route> route_;
    const Callback callback_;
    const std::uint64_t id_;
};

} // namespace internal
} // namespace tdlua
