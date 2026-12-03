// Copyright (c) 2026 Giuseppe Marino
// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "tdlua/common/internal_route.h"
#include "tdlua/common/failure_cleanup.h"
#include "tdlua/common/identity_history.h"
#include "tdlua/common/transport.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>

namespace tdlua {
namespace receiver {

enum class Failure { None, Source, Routing, OutOfMemory };
inline const char *failureMessage(Failure failure) noexcept
{
    switch (failure) {
    case Failure::OutOfMemory:
        return "tdlua: receiver out of memory";
    case Failure::Routing:
        return "tdlua: receiver routing failure";
    case Failure::Source:
        return "tdlua: receiver failed";
    default:
        return "tdlua: receiver unavailable";
    }
}
enum class State { Stopped, Running, Stopping, Failed };
enum class Pop { Item, Timeout, Closed, Failed };

struct GenericBufferMetrics {
    std::atomic<std::uint64_t> dropped_overflow{0};
    std::atomic<std::uint64_t> dropped_expired{0};
};

class GenericTicket {
  public:
    using Clock = std::chrono::steady_clock;
    enum class DropReason { None, Overflow, Expired };

    GenericTicket(Clock::time_point acquired, std::chrono::seconds ttl,
                  std::shared_ptr<GenericBufferMetrics> metrics,
                  std::shared_ptr<std::atomic<std::size_t>> pending)
        : acquired_(acquired), expires_(acquired + ttl), metrics_(std::move(metrics)),
          pending_(std::move(pending)),
          reason_(DropReason::None)
    {
        pending_->fetch_add(1, std::memory_order_relaxed);
    }
    ~GenericTicket() { retire(DropReason::None); }
    bool active(Clock::time_point now = Clock::now()) noexcept
    {
        if (!active_.load(std::memory_order_acquire)) return false;
        if (now >= expires_) retire(DropReason::Expired);
        return active_.load(std::memory_order_acquire);
    }
    void retire(DropReason reason) noexcept
    {
        bool expected = true;
        if (!active_.compare_exchange_strong(expected, false,
                                             std::memory_order_acq_rel)) return;
        reason_.store(reason, std::memory_order_release);
        pending_->fetch_sub(1, std::memory_order_relaxed);
        if (reason == DropReason::Overflow)
            metrics_->dropped_overflow.fetch_add(1, std::memory_order_relaxed);
        else if (reason == DropReason::Expired)
            metrics_->dropped_expired.fetch_add(1, std::memory_order_relaxed);
    }
    DropReason reason() const noexcept { return reason_.load(std::memory_order_acquire); }
    Clock::time_point acquiredAt() const noexcept { return acquired_; }

  private:
    Clock::time_point acquired_;
    Clock::time_point expires_;
    std::shared_ptr<GenericBufferMetrics> metrics_;
    std::shared_ptr<std::atomic<std::size_t>> pending_;
    std::atomic<bool> active_{true};
    std::atomic<DropReason> reason_;
};

template <class Value> struct Envelope {
    int client = 0;
    bool terminal = false;
    std::uint64_t request_id = 0;
    std::uint64_t sequence = 0;
    ResponseClass response_class = ResponseClass::GenericRaw;
    std::string event_type;
    // Set by a backend that can report the type structurally (get_id()) instead
    // of formatting the object. Zero means "not classified numerically".
    std::int32_t event_type_id = 0;
    std::chrono::steady_clock::time_point acquired_at;
    std::chrono::steady_clock::time_point backend_received;
    std::shared_ptr<GenericTicket> generic_ticket;
    Value value;
};

template <class Value> class Source {
  public:
    virtual ~Source()
    {
    }
    // Assign a source to one Runtime only. Shared ownership permits producer
    // and test controls, never a second receive consumer. JsonRuntime creates
    // its private source once and preserves it across worker generations.
    // False means timeout. Failure is an exception; lifetime belongs to Runtime.
    virtual bool receive(std::chrono::milliseconds timeout, Envelope<Value> &item) = 0;
    // Same receive owner, after public failure. No dispatch or runtime locks.
    virtual void cleanupAfterFailure(std::chrono::milliseconds) noexcept
    {
    }
    virtual bool projectUpdate(const Envelope<Value> &, const internal::Route &,
                               internal::Update &) const { return false; }
    virtual internal::Reply projectReply(const Envelope<Value> &, std::size_t) const
    { return {}; }
    virtual void terminalPublished(int)
    {
    }
};

struct MailboxStats {
    std::uint64_t enqueued = 0, dequeued = 0, abandoned = 0, generic_dropped = 0;
    std::size_t depth = 0, high_water = 0;
};

template <class Value> class Mailbox {
  public:
    Pop popUntil(std::chrono::steady_clock::time_point deadline, Envelope<Value> &item)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            const Pop status = popLocked(item);
            if (status != Pop::Timeout || localWorkLocked() ||
                std::chrono::steady_clock::now() >= deadline)
                return status;
            changed_.wait_until(lock, deadline);
        }
    }
    Pop tryPop(Envelope<Value> &item)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return popLocked(item);
    }
    MailboxStats stats() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_;
    }
    Failure failure() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return failure_;
    }
    // Level state, read-only observation. A terminal mailbox is still work: the
    // owner must observe the terminal once before the client is forgotten.
    // Named terminalState() because terminal() is the state transition.
    bool terminalState() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return terminal_;
    }
    void bindInternalWork(std::shared_ptr<std::atomic<bool>> work)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        internal_work_ = std::move(work);
    }
    void bindMediaWork(std::shared_ptr<std::atomic<bool>> work)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        media_work_ = std::move(work);
    }

    void signalInternalWork() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed_.notify_all();
    }
    bool hasWork() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_.depth != 0 || failure_ != Failure::None || terminal_ ||
            localWorkLocked();
    }
    void publish(Envelope<Value> item)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (orphan_)
            ++stats_.abandoned;
        else {
            queue_.push_back(std::move(item));
            ++stats_.enqueued;
            stats_.depth = queue_.size();
            if (stats_.depth > stats_.high_water)
                stats_.high_water = stats_.depth;
        }
        changed_.notify_all();
    }
    bool eraseGeneric(const std::shared_ptr<GenericTicket> &ticket)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = queue_.begin(); it != queue_.end(); ++it) {
            if (it->generic_ticket == ticket) {
                queue_.erase(it);
                ++stats_.generic_dropped;
                stats_.depth = queue_.size();
                changed_.notify_all();
                return true;
            }
        }
        return false;
    }
    void terminal()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        terminal_ = true;
        changed_.notify_all();
    }
    void fail(Failure failure)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failure_ == Failure::None)
            failure_ = failure;
        changed_.notify_all();
    }
    // Explicit abandonment on close/VM teardown, never a pressure drop.
    void abandon()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        orphan_ = true;
        stats_.abandoned += queue_.size();
        queue_.clear();
        stats_.depth = 0;
        changed_.notify_all();
    }
#ifdef TDLUA_TESTING
    void notifySpurious()
    {
        changed_.notify_all();
    }
#endif
  private:
    Pop popLocked(Envelope<Value> &item)
    {
        while (!queue_.empty()) {
            if (queue_.front().generic_ticket &&
                !queue_.front().generic_ticket->active()) {
                queue_.pop_front();
                ++stats_.generic_dropped;
                stats_.depth = queue_.size();
                continue;
            }
            item = std::move(queue_.front());
            queue_.pop_front();
            ++stats_.dequeued;
            stats_.depth = queue_.size();
            return Pop::Item;
        }
        if (failure_ != Failure::None)
            return Pop::Failed;
        if (terminal_ || orphan_)
            return Pop::Closed;
        return Pop::Timeout;
    }
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Envelope<Value>> queue_;
    MailboxStats stats_;
    Failure failure_ = Failure::None;
    bool terminal_ = false, orphan_ = false;
    bool localWorkLocked() const noexcept
    {
        return (internal_work_ && internal_work_->load()) || (media_work_ && media_work_->load());
    }
    std::shared_ptr<std::atomic<bool>> internal_work_, media_work_;
};

struct RuntimeStats {
    State state = State::Stopped;
    std::uint64_t generation = 0, received = 0, published = 0;
    std::uint64_t abandoned = 0, close_timeouts = 0, failures = 0, receive_calls = 0;
    std::uint64_t dropped_unsolicited = 0;
    std::uint64_t generic_raw = 0, managed_protected = 0, lifecycle_objects = 0;
    std::uint64_t unknown_correlated = 0, dropped_by_handler_filter = 0;
    std::uint64_t dropped_overflow = 0, dropped_expired = 0;
    std::size_t generic_pending = 0;
    std::uint64_t enqueued = 0, dequeued = 0;
    std::size_t depth = 0, high_water = 0;
    std::size_t owners = 0, clients = 0, tombstones = 0;
    std::size_t identities = 0, identity_blocks = 0;
    bool joinable = false;
    bool idle = false;
    std::size_t active_demands = 0, pending_one_shots = 0;
    std::size_t driver_demands = 0, request_demands = 0;
    std::size_t lifecycle_demands = 0, one_shot_demands = 0;
    std::size_t watch_demands = 0, watch_leases = 0;
    std::size_t consumer_interests = 0;
    std::size_t handler_only_consumers = 0;
    std::size_t subscription_interests = 0;
    std::uint64_t dropped_subscription_overflow = 0;
    std::uint64_t dropped_subscription_expired = 0;
    std::uint64_t watch_receive_calls = 0, empty_receive_calls = 0;
};

// Cross-thread readiness notification. Implementations are called from the
// receiver worker or a lifecycle coordinator, never while the receiver mutex is
// held. A sink must be non-blocking, noexcept, free of locks that can lead back
// into Runtime, and must never call Lua. A null sink disables notification and
// leaves every observable behaviour of v0.5.1 unchanged.
class ReadinessSink {
  public:
    virtual ~ReadinessSink()
    {
    }
    // A client of this owner has new observable work.
    virtual void ringClient(int) noexcept = 0;
    // The owner is stopping or detaching; wake a parked host.
    virtual void ringOwner(std::uint64_t) noexcept = 0;
    // The runtime failed: every owner is affected.
    virtual void broadcast() noexcept = 0;
    // The client/owner can no longer be observed. Called after the receiver lock
    // is released; implementations must drop their mailbox references.
    virtual void unbindClient(int) noexcept = 0;
    virtual void unbindOwner(std::uint64_t) noexcept = 0;
};

// Payload and Source have no Lua dependency. Registry -> mailbox is the
// lock order for routing. Admission also nests registry -> ledger. Source
// receive, terminal acknowledgments, join and hooks execute without those locks.
template <class Value> class Runtime {
  public:
    using Box = Mailbox<Value>;
    class DemandLease {
      public:
        DemandLease() noexcept : runtime_(nullptr), token_(0) {}
        DemandLease(Runtime *runtime, std::uint64_t token) noexcept
            : runtime_(runtime), token_(token) {}
        DemandLease(DemandLease &&other) noexcept
            : runtime_(other.runtime_), token_(other.token_)
        {
            other.runtime_ = nullptr;
            other.token_ = 0;
        }
        DemandLease &operator=(DemandLease &&other) noexcept
        {
            if (this != &other) {
                release();
                runtime_ = other.runtime_;
                token_ = other.token_;
                other.runtime_ = nullptr;
                other.token_ = 0;
            }
            return *this;
        }
        ~DemandLease() { release(); }
        DemandLease(const DemandLease &) = delete;
        DemandLease &operator=(const DemandLease &) = delete;
        explicit operator bool() const noexcept { return runtime_ != nullptr; }
        void release() noexcept
        {
            if (runtime_) runtime_->releaseDriver(token_);
            runtime_ = nullptr;
            token_ = 0;
        }
      private:
        Runtime *runtime_;
        std::uint64_t token_;
    };
    // Persistent transport demand, independent of driver/one-shot/lifecycle
    // demand. It keeps the worker reading the source while no owner call is
    // blocked. It is retention-neutral: it never counts as a driver in
    // publish(), so it cannot preserve unsolicited updates by itself.
    class WatchLease {
      public:
        WatchLease() noexcept : runtime_(nullptr), token_(0) {}
        WatchLease(Runtime *runtime, std::uint64_t token) noexcept
            : runtime_(runtime), token_(token) {}
        WatchLease(WatchLease &&other) noexcept
            : runtime_(other.runtime_), token_(other.token_)
        {
            other.runtime_ = nullptr;
            other.token_ = 0;
        }
        WatchLease &operator=(WatchLease &&other) noexcept
        {
            if (this != &other) {
                release();
                runtime_ = other.runtime_;
                token_ = other.token_;
                other.runtime_ = nullptr;
                other.token_ = 0;
            }
            return *this;
        }
        ~WatchLease() { release(); }
        WatchLease(const WatchLease &) = delete;
        WatchLease &operator=(const WatchLease &) = delete;
        explicit operator bool() const noexcept { return runtime_ != nullptr; }
        void release() noexcept
        {
            if (runtime_) runtime_->releaseWatch(token_);
            runtime_ = nullptr;
            token_ = 0;
        }
      private:
        Runtime *runtime_;
        std::uint64_t token_;
    };
    struct Hooks {
        std::function<void(const Envelope<Value> &)> before_publish;
        std::function<void()> after_publish;
        std::function<std::chrono::steady_clock::time_point()> now;
    };
    explicit Runtime(std::shared_ptr<Source<Value>> source,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds(100),
                     Hooks hooks = Hooks(), std::size_t generic_capacity = 1024,
                     std::chrono::seconds generic_ttl = std::chrono::seconds(120))
        : source_(std::move(source)), timeout_(timeout), hooks_(std::move(hooks)),
          generic_capacity_(generic_capacity), generic_ttl_(generic_ttl),
          generic_metrics_(std::make_shared<GenericBufferMetrics>()),
          subscription_metrics_(std::make_shared<GenericBufferMetrics>())
    {
        if (!source_ || timeout_.count() <= 0 || generic_capacity_ == 0 ||
            generic_ttl_.count() <= 0)
            throw std::invalid_argument("invalid receiver source/timeout");
    }
    ~Runtime()
    {
        stopAndJoin();
        for (auto &entry : entries_)
            if (entry.second.route) entry.second.route->close(internal::LocalState::Revoked);
    }
    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;

    std::uint64_t attachOwner()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (failure_ != Failure::None)
            throw std::runtime_error(failureMessage(failure_));
        reapLocked(lock);
        if (failure_ != Failure::None)
            throw std::runtime_error(failureMessage(failure_));
        const auto owner = ++next_owner_;
        owners_.insert(owner);
        return owner;
    }
    // Cleanup observes TDLib termination independently of public dispatch.
    void cleanupTerminal(int id)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        auto it = entries_.find(id);
        if (it == entries_.end())
            return;
        auto sink = it->second.route ? sink_ : nullptr;
        it->second.terminal = true;
        closeInternalLocked(it->second, internal::LocalState::TransportTerminal, true);
        clearDemandLocked(id, it->second);
        it->second.box->terminal();
        if (it->second.orphan) {
            accumulateRetiredLocked(it->second.box);
            entries_.erase(it);
        }
        lock.unlock();
        if (sink) sink->ringClient(id);
    }
    void detachOwner(std::uint64_t owner)
    {
        std::shared_ptr<ReadinessSink> sink;
        std::unique_lock<std::mutex> lock(mutex_);
        sink = sink_;
        owners_.erase(owner);
        const bool another_owner_can_finish_lifecycle =
            !owners_.empty() && state_ != State::Failed;
        for (auto it = entries_.begin(); it != entries_.end();) {
            Entry &entry = it->second;
            if (entry.owner == owner && !entry.orphan) {
                entry.orphan = true;
                closeInternalLocked(entry, internal::LocalState::Revoked);
                if (another_owner_can_finish_lifecycle) {
                    // No Lua driver or ordinary reply consumer survives this
                    // owner. Keep only accepted close/destroy lifecycle work
                    // alive so the shared receiver can observe its terminal.
                    clearDriverDemandLocked(it->first, entry);
                    entry.consumer_interests = 0;
                    entry.handler_only_consumers = 0;
                    entry.handler_types.clear();
                    entry.handler_type_ids.clear();
                    entry.handler_type_id_by_name.clear();
                    entry.subscription_generic = 0;
                    entry.subscription_handlers = 0;
                    entry.pending_requests.clear();
                    for (auto request = entry.protected_requests.begin();
                         request != entry.protected_requests.end();) {
                        if (request->second != ResponseClass::Lifecycle)
                            request = entry.protected_requests.erase(request);
                        else
                            ++request;
                    }
                    ++generation_;
                    changed_.notify_all();
                } else {
                    // The last owner retains the established stop/join and
                    // bounded cleanup contract; no demand may prevent stop.
                    clearDemandLocked(it->first, entry);
                }
                entry.box->abandon();
            }
            if (entry.owner == owner && entry.terminal) {
                accumulateRetiredLocked(entry.box);
                it = entries_.erase(it);
            } else
                ++it;
        }
        if (owners_.empty())
            requestStopLocked();
        reapLocked(lock);
        // The receiver lock is released: a parked host is woken before its
        // owner mapping disappears, then the sink drops every reference.
        lock.unlock();
        if (sink) {
            sink->ringOwner(owner);
            sink->unbindOwner(owner);
        }
    }
    std::pair<int, std::shared_ptr<Box>> createClient(std::uint64_t owner,
                                                      const std::function<int()> &create_id)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (failure_ != Failure::None)
            throw std::runtime_error(failureMessage(failure_));
        reapLocked(lock);
        if (!owners_.count(owner))
            throw std::logic_error("tdlua: VM owner unavailable");
        if (failure_ != Failure::None)
            throw std::runtime_error(failureMessage(failure_));
        std::shared_ptr<Box> box(new Box());
        const int id = create_id(); // nonblocking ID allocator, no receive
        if (known_ids_.contains(id))
            throw std::logic_error("receiver client ID reused");
        // Reserve identity metadata during create. Retirement and VM teardown
        // must not allocate while handling an out-of-memory worker failure.
        known_ids_.insert(id);
        Entry entry;
        entry.owner = owner;
        entry.box = box;
        entry.generic_pending.reset(new std::atomic<std::size_t>(0));
        entries_.emplace(id, std::move(entry));
        return {id, box};
    }
    void forget(int id, bool timed_out = false)
    {
        std::shared_ptr<ReadinessSink> sink;
        std::unique_lock<std::mutex> lock(mutex_);
        sink = sink_;
        auto found = entries_.find(id);
        if (found != entries_.end() && !found->second.orphan) {
            Entry &entry = found->second;
            entry.orphan = true;
            closeInternalLocked(entry, internal::LocalState::Revoked);
            if (entry.terminal) {
                clearDemandLocked(id, entry);
            } else {
                clearDriverDemandLocked(id, entry);
                entry.consumer_interests = 0;
                entry.handler_only_consumers = 0;
                entry.handler_types.clear();
                entry.handler_type_ids.clear();
                entry.handler_type_id_by_name.clear();
                entry.subscription_generic = 0;
                entry.subscription_handlers = 0;
            }
            entry.box->abandon();
            if (timed_out && !entry.terminal)
                ++stats_.close_timeouts;
            if (entry.terminal) {
                accumulateRetiredLocked(entry.box);
                entries_.erase(found);
            }
        }
        // Failed cleanup is runtime work, not a per-client close operation.
        // Keep it asynchronous while VM owners exist; last-owner detach joins.
        if (state_ != State::Failed || owners_.empty())
            reapLocked(lock);
        lock.unlock();
        if (sink) sink->unbindClient(id);
    }
    bool clientTerminal(int id) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = entries_.find(id);
        return found == entries_.end() || found->second.terminal;
    }
    // True while the client is still part of this runtime (not forgotten or
    // retired). Readiness uses it to invalidate a view after a client is
    // garbage-collected without touching the VM Lua state.
    bool clientKnown(int id) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = entries_.find(id);
        return found != entries_.end() && !found->second.orphan;
    }
    // A finalizer can hand off TDLib's client-only disposal without issuing
    // a request itself. The callback owns no facade, VM or media session.
    bool scheduleDisposal(int id, std::function<void()> dispose)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = entries_.find(id);
        if (!dispose || found == entries_.end() || found->second.orphan ||
            found->second.terminal || found->second.disposal_queued ||
            state_ == State::Failed || state_ == State::Stopping)
            return false;
        startLocked();
        disposals_.emplace_back(id, std::move(dispose));
        found->second.disposal_queued = true;
        ++generation_;
        changed_.notify_all();
        return true;
    }

    void stopAndJoin()
    {
        std::shared_ptr<ReadinessSink> sink;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            sink = sink_;
            requestStopLocked();
            reapLocked(lock);
        }
        // Shutdown is a readiness transition too: a parked host must be able to
        // observe Stopped without waiting for its idle timeout.
        if (sink) sink->broadcast();
    }
    void coordinate()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        reapLocked(lock);
    }
    std::shared_ptr<internal::Route> attachInternal(int id, std::uint64_t owner,
                                                     internal::Route::Options options)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = entries_.find(id);
        if (failure_ != Failure::None || state_ == State::Stopping || found == entries_.end() ||
            found->second.owner != owner || found->second.orphan || found->second.terminal ||
            found->second.lifecycle_demands || found->second.route)
            return {};
        if (!internal_budget_) internal_budget_ = std::make_shared<internal::Budget>();
        auto sink = sink_;
        std::weak_ptr<Box> box = found->second.box;
        auto route = std::make_shared<internal::Route>(internal_budget_, std::move(options),
            [sink, box, id] {
                if (auto mailbox = box.lock()) mailbox->signalInternalWork();
                if (sink) sink->ringClient(id);
            });
        startLocked();
        route->start();
        found->second.box->bindInternalWork(route->ownerWork());
        found->second.route = route;
        capture_internal_timing_.store(true, std::memory_order_relaxed);
        ++generation_;
        changed_.notify_all();
        return route;
    }

    std::shared_ptr<Box> ownerMailbox(int id, std::uint64_t owner)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(id);
        if (it == entries_.end() || it->second.owner != owner ||
            it->second.orphan || it->second.terminal || failure_ != Failure::None)
            return {};
        return it->second.box;
    }

    bool ownsInternal(int id, std::uint64_t owner,
                      const std::shared_ptr<internal::Route> &route) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto entry = entries_.find(id);
        return route && entry != entries_.end() && !entry->second.orphan &&
            entry->second.owner == owner && entry->second.route == route;
    }

    bool expectsInternalReply(int id, std::uint64_t request_id) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto entry = entries_.find(id);
        std::size_t limit = 0;
        return entry != entries_.end() && entry->second.route &&
            entry->second.route->replyLimit(request_id, limit);
    }

    bool capturesInternalTiming() const noexcept
    {
        return capture_internal_timing_.load(std::memory_order_relaxed);
    }

    // Prepare may allocate but cannot submit to TDLib. Once transmit begins,
    // a thrown exception cannot prove that the backend rejected the request.
    template <class Prepare>
    std::shared_ptr<internal::Waiter> sendInternal(
        FailureCleanup &ledger, int id, const std::shared_ptr<internal::Route> &route,
        const internal::Route::Resource &resource, internal::Lane lane,
        internal::Charge charge, internal::Route::Continuation continuation, Prepare prepare)
    {
        std::uint64_t request_id;
        std::shared_ptr<internal::Waiter> waiter;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto entry = entries_.find(id);
            if (!route || entry == entries_.end() || entry->second.route != route ||
                failure_ != Failure::None || entry->second.orphan || entry->second.terminal ||
                entry->second.lifecycle_demands)
                return {};
            if (!next_internal_id_)
                throw std::overflow_error("tdlua: internal request ID exhausted");
            request_id = next_internal_id_++;
            waiter = route->admit(request_id, resource, lane, charge.request_bytes, charge.reply_bytes,
                                  std::move(continuation));
        }
        if (!waiter) return {};
        try {
            auto transmit = prepare(request_id);
            if (!admitSend(ledger, id, false, request_id, ResponseClass::Internal)) {
                route->settle(request_id, internal::Outcome::Rejected);
                return waiter;
            }
            try {
                transmit();
            } catch (...) {
                ledger.endSend(id, false, false);
                route->settle(request_id, internal::Outcome::Ambiguous);
                return waiter;
            }
            ledger.endSend(id, false, true);
        } catch (...) {
            route->settle(request_id, internal::Outcome::Rejected);
        }
        return waiter;
    }

    // Registry -> ledger. fail() uses the same registry mutex, so a successful
    // admission precedes the public Failed transition or is rejected. No I/O,
    // hooks or user callbacks execute inside this critical section.
    bool admitSend(FailureCleanup &ledger, int id, bool close)
    {
        return admitSend(ledger, id, close, 0);
    }
    bool admitSend(FailureCleanup &ledger, int id, bool close, std::uint64_t request_id,
                   ResponseClass response_class = ResponseClass::GenericRaw)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failure_ != Failure::None) {
            if (close)
                return false;
            throw std::runtime_error(failureMessage(failure_));
        }
        const bool internal_request = response_class == ResponseClass::Internal;
        if (internal_request != internal::isInternalId(request_id))
            throw std::logic_error("tdlua: request ID belongs to another route");
        auto found = entries_.find(id);
        if (internal_request && (close || found == entries_.end() || found->second.orphan ||
            found->second.terminal || found->second.lifecycle_demands || !found->second.route ||
            !found->second.route->pending(request_id)))
            return false;
        if (!ledger.beginSend(id, close))
            return false;
        if (internal_request) return true; // has separate accounting and receive demand

        bool pending_added = false;
        bool lifecycle_added = false;
        const bool requires_receive_demand =
            close || response_class != ResponseClass::GenericRaw;
        try {
            if (found != entries_.end()) {
                if (requires_receive_demand) startLocked();
                // Raw responses are generic payloads. They no longer create
                // one persistent receiver demand per fire-and-forget send.
                if (request_id && requires_receive_demand) {
                    ++found->second.pending_requests[request_id];
                    pending_added = true;
                }
                if (request_id && (close || response_class != ResponseClass::GenericRaw))
                    found->second.protected_requests[request_id] = close
                        ? ResponseClass::Lifecycle : response_class;
                if (close) {
                    ++found->second.lifecycle_demands;
                    lifecycle_added = true;
                }
                ++generation_;
                changed_.notify_all();
            }
        } catch (...) {
            if (found != entries_.end()) {
                if (pending_added) erasePendingRequestLocked(found->second, request_id);
                if (request_id) found->second.protected_requests.erase(request_id);
                if (lifecycle_added && found->second.lifecycle_demands)
                    --found->second.lifecycle_demands;
            }
            ledger.endSend(id, close, false);
            throw;
        }
        return true;
    }
    void endSend(int id, bool close, std::uint64_t request_id, bool sent) noexcept
    {
        std::unique_lock<std::mutex> lock(mutex_);
        auto found = entries_.find(id);
        if (found != entries_.end() && close && sent && found->second.route) {
            closeInternalLocked(found->second, internal::LocalState::Revoked);
            auto sink = sink_;
            auto box = found->second.box;
            lock.unlock();
            box->signalInternalWork();
            if (sink) sink->ringClient(id);
            return;
        }
        if (found != entries_.end() && !sent) {
            if (request_id)
                erasePendingRequestLocked(found->second, request_id);
            found->second.protected_requests.erase(request_id);
            if (close && found->second.lifecycle_demands)
                --found->second.lifecycle_demands;
            ++generation_;
            changed_.notify_all();
        }
    }
    DemandLease acquireDriver(int id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = entries_.find(id);
        if (found == entries_.end() || found->second.terminal)
            return DemandLease();
        startLocked();
        const std::uint64_t token = ++next_demand_token_;
        driver_tokens_.emplace(token, id);
        ++found->second.active_drivers;
        ++generation_;
        changed_.notify_all();
        return DemandLease(this, token);
    }
    // Persistent transport demand, balanced by WatchLease. It returns an empty
    // lease when the client is unknown, terminal, orphaned, or the runtime is
    // stopping/failed; callers must test it. It never changes retention.
    WatchLease acquireWatch(int id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failure_ != Failure::None || state_ == State::Stopping ||
            state_ == State::Failed)
            return WatchLease();
        auto found = entries_.find(id);
        if (found == entries_.end() || found->second.terminal ||
            found->second.orphan)
            return WatchLease();
        // Only a previous generation that has not been joined is unusable; a
        // running generation is naturally joinable at shutdown.
        if (state_ != State::Running && (worker_.joinable() || joining_))
            return WatchLease();
        startLocked();
        const std::uint64_t token = ++next_watch_token_;
        watch_tokens_.emplace(token, id);
        ++found->second.watch_demands;
        ++generation_;
        changed_.notify_all();
        return WatchLease(this, token);
    }
    // Optional cross-thread notification. A null sink is the v0.5.1 behaviour.
    void setReadinessSink(std::shared_ptr<ReadinessSink> sink)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sink_ = std::move(sink);
    }
    // Application interest affects retention only. It deliberately does not
    // start the shared receiver or count as transport demand.
    bool setConsumerInterest(int id, bool active)
    { return setConsumerInterest(id, active, true); }
    bool setConsumerInterest(int id, bool active, bool generic)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = entries_.find(id);
        if (found == entries_.end() || found->second.terminal)
            return false;
        std::size_t &count = generic ? found->second.consumer_interests
                                     : found->second.handler_only_consumers;
        if (active) {
            ++count;
        } else if (count) {
            --count;
        }
        ++generation_;
        changed_.notify_all();
        return true;
    }
    // Retention interest for an embedded subscription. It creates no transport
    // demand: acquireWatch() does. Traditional consumers always win; when this
    // is the only interest on the client, unsolicited updates are bounded by the
    // existing GenericTicket capacity/TTL with a separate overflow metric.
    bool setSubscriptionInterest(int id, bool active, bool generic)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = entries_.find(id);
        if (found == entries_.end() || found->second.terminal ||
            found->second.orphan)
            return false;
        std::size_t &count = generic ? found->second.subscription_generic
                                     : found->second.subscription_handlers;
        if (active) {
            ++count;
        } else if (count) {
            --count;
        }
        ++generation_;
        changed_.notify_all();
        return true;
    }
    bool setHandlerRegistered(int id, const std::string &type, bool active)
    {
        return updateHandlerRegistration(id, type, 0, active);
    }
    // A backend that knows the numeric td_api type resolves the name once at
    // registration, so classification never formats an envelope. Both
    // overloads update the same pair of refcounts: the recorded id lets a
    // textual off() release a numeric registration and vice versa.
    bool setHandlerRegistered(int id, const std::string &type,
                              std::int32_t type_id, bool active)
    {
        return updateHandlerRegistration(id, type, type_id, active);
    }
    // Shared, allocation-free release of one reference for a name. Used by the
    // atomic update path on its copies and by releaseHandlerRegistration on
    // the live maps, so both implement the same refcount and id-association
    // rules. Returns false when the name has no live reference.
    static bool releaseHandlerEntry(std::map<std::string, unsigned> &types,
                                    std::map<std::int32_t, unsigned> &ids,
                                    std::map<std::string, std::int32_t> &by_name,
                                    const std::string &type) noexcept
    {
        auto registration = types.find(type);
        if (registration == types.end() || registration->second == 0)
            return false;
        auto known = by_name.find(type);
        if (known != by_name.end()) {
            auto by_id = ids.find(known->second);
            if (by_id != ids.end()) {
                if (by_id->second > 1) --by_id->second;
                else ids.erase(by_id);
            }
        }
        if (registration->second > 1) {
            --registration->second;
        } else {
            types.erase(registration);
            by_name.erase(type);
        }
        return true;
    }
    // handler_types is the authoritative refcount per name. handler_type_ids
    // mirrors it per numeric id and handler_type_id_by_name remembers the id
    // learned for a name, so a textual off() releases a numeric registration
    // and vice versa. The invariant is
    //   handler_type_ids[i] == number of active registrations whose name is
    //   mapped to i
    // for every id present, and a name is mapped only while it is active.
    //
    // The whole update works on copies: an allocation failure leaves the
    // client's registration state untouched.
    bool updateHandlerRegistration(int id, const std::string &type,
                                   std::int32_t type_id, bool active)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = entries_.find(id);
        if (found == entries_.end() || found->second.terminal) return false;
        Entry &entry = found->second;
        std::map<std::string, unsigned> types = entry.handler_types;
        std::map<std::int32_t, unsigned> ids = entry.handler_type_ids;
        std::map<std::string, std::int32_t> by_name = entry.handler_type_id_by_name;
        if (active) {
            // Refcounted: two independent views (or a Lua handler plus a
            // C++ host) may register the same type and unsubscribe
            // independently.
            auto known = by_name.find(type);
            if (known != by_name.end()) {
                // The first learned association wins; a later registration
                // with a different id for the same name keeps the old one.
                ++types[type];
                ++ids[known->second];
            } else if (type_id != 0) {
                // Learn the association and cover registrations that arrived
                // before it was known.
                by_name.emplace(type, type_id);
                unsigned &count = types[type];
                ++count;
                ids[type_id] += count;
            } else {
                ++types[type];
            }
        } else {
            releaseHandlerEntry(types, ids, by_name, type);
        }
        entry.handler_types.swap(types);
        entry.handler_type_ids.swap(ids);
        entry.handler_type_id_by_name.swap(by_name);
        ++generation_;
        changed_.notify_all();
        return true;
    }
    // Allocation-free release of one registration reference, used by the Lua
    // binding for off() and for rolling back a receiver registration whose Lua
    // handler failed to publish. Unlike updateHandlerRegistration it does not
    // copy the maps, so std::bad_alloc cannot leave the receiver with interest
    // for a handler that was never installed. It mirrors the inactive branch:
    // one reference of the name is released and the learned id association is
    // dropped when the last reference goes away. Safe on an absent name.
    bool releaseHandlerRegistration(int id, const std::string &type) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = entries_.find(id);
        if (found == entries_.end() || found->second.terminal) return false;
        Entry &entry = found->second;
        if (!releaseHandlerEntry(entry.handler_types, entry.handler_type_ids,
                                 entry.handler_type_id_by_name, type))
            return false;
        ++generation_;
        changed_.notify_all();
        return true;
    }
    // True when retention for this client can be decided by a handler type,
    // so a backend must classify an unsolicited envelope before publishing it.
    //
    // A registered handler type is itself a retention interest, even without a
    // handler-only consumer: an update of that type must survive a gap between
    // driving calls when another demand keeps the worker reading. A
    // subscription handler selects by type; a generic consumer or a generic
    // subscription alone preserves everything. The decision ignores the other
    // interests on purpose: classification runs before publication and takes
    // the runtime mutex at a different time, so a generic interest that
    // disappears in between must not cost the envelope its type. The price is
    // one extra classification when another interest would have preserved the
    // envelope anyway: the object is formatted, and a matching handler update
    // beside a generic consumer then follows the existing selected-handler
    // retention rule instead of taking a generic capacity/TTL ticket.
    bool needsHandlerType(int id) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = entries_.find(id);
        if (found == entries_.end()) return false;
        const auto& entry = found->second;
        return entry.handler_only_consumers != 0 ||
               entry.subscription_handlers != 0 ||
               !entry.handler_types.empty() ||
               !entry.handler_type_ids.empty();
    }

    // Classifies an unsolicited envelope through describe() when the
    // retention policy above needs the type. describe() must return the same
    // textual shape the handler registry uses ("updateFoo ...": the first
    // token before a space, brace or newline). It is not called when the
    // type is not needed, so the common path does not format the object.
    template<class Describe>
    void classifyForRetention(int id, Envelope<Value> &item, Describe &&describe)
    {
        if (!item.event_type.empty() || item.request_id != 0 || item.terminal)
            return;
        if (!needsHandlerType(id)) return;
        const std::string description = describe();
        const auto delimiter = description.find_first_of(" {\n");
        item.event_type = description.substr(0, delimiter);
    }
    // Structural classification: the backend already knows the numeric type, so
    // nothing is formatted and nested fields are never visited.
    void classifyForRetentionId(int id, Envelope<Value> &item, std::int32_t type_id)
    {
        if (type_id == 0) return;
        if (item.event_type_id != 0 || !item.event_type.empty() ||
            item.request_id != 0 || item.terminal)
            return;
        if (!needsHandlerType(id)) return;
        item.event_type_id = type_id;
    }
    bool requestOneShot(int id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = entries_.find(id);
        if (found == entries_.end() || found->second.terminal)
            return false;
        startLocked();
        found->second.one_shot_pending = true;
        ++generation_;
        changed_.notify_all();
        return true;
    }
    Pop receiveMailbox(int id, Box &box, double timeout, Envelope<Value> &item)
    {
        if (!(timeout > 0)) {
            const Pop status = box.tryPop(item);
            if (status == Pop::Timeout)
                requestOneShot(id);
            return status;
        }
        // This lease covers only the C++ mailbox wait. Backend dispatch and
        // scheduler callbacks run after this function returns, outside its
        // lifetime and outside any Lua longjmp boundary.
        auto demand = acquireDriver(id);
        const auto now = std::chrono::steady_clock::now();
        const double max_wait =
            std::chrono::duration<double>(
                std::chrono::steady_clock::time_point::max() - now).count();
        const auto deadline = timeout >= max_wait
                                  ? std::chrono::steady_clock::time_point::max()
                                  : now + std::chrono::duration_cast<
                                              std::chrono::steady_clock::duration>(
                                              std::chrono::duration<double>(timeout));
        return box.popUntil(deadline, item);
    }
    void checkHealthy() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failure_ != Failure::None)
            throw std::runtime_error(failureMessage(failure_));
    }
#ifdef TDLUA_TESTING
    std::size_t handlerRegistrationCountForTesting(
        int id, const std::string &type) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = entries_.find(id);
        if (found == entries_.end()) return 0;
        const auto registration = found->second.handler_types.find(type);
        return registration == found->second.handler_types.end()
                   ? 0
                   : registration->second;
    }
    std::size_t genericPendingForTesting(int id) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = entries_.find(id);
        return found == entries_.end()
                   ? 0
                   : found->second.generic_pending->load(std::memory_order_relaxed);
    }
    std::size_t genericTicketMetadataForTesting(int id) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = entries_.find(id);
        return found == entries_.end() ? 0 : found->second.generic_fifo.size();
    }
    // Test transport substitution only: the source has not materialized this
    // allocated identity and cannot have any response in flight.
    void discardUnmaterializedClient(int id)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        auto found = entries_.find(id);
        if (found != entries_.end()) {
            found->second.box->abandon();
            accumulateRetiredLocked(found->second.box);
            entries_.erase(found);
        }
        reapLocked(lock);
    }
    bool waitForNoOwners(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, timeout, [this] { return owners_.empty(); });
    }
    bool waitForState(State state, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, timeout, [&] { return state_ == state; });
    }
    bool waitForIdle(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, timeout, [this] {
            return state_ == State::Running && demandCountLocked() == 0 && !receiving_;
        });
    }
    bool waitForReceived(std::uint64_t count, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, timeout, [this, count] {
            return stats_.received >= count;
        });
    }
    bool waitForClassified(std::uint64_t count, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, timeout, [this, count] {
            return stats_.published + stats_.dropped_unsolicited >= count;
        });
    }
#endif
    RuntimeStats stats() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        RuntimeStats result = stats_;
        result.state = state_;
        result.owners = owners_.size();
        result.clients = entries_.size();
        for (const auto &pair : entries_) {
            if (pair.second.orphan && !pair.second.terminal)
                ++result.tombstones;
            const auto box = pair.second.box->stats();
            result.abandoned += box.abandoned;
            result.enqueued += box.enqueued;
            result.dequeued += box.dequeued;
            result.depth += box.depth;
            if (box.high_water > result.high_water)
                result.high_water = box.high_water;
        }
        result.identities = known_ids_.identities();
        result.identity_blocks = known_ids_.blocks();
        result.watch_leases = watch_tokens_.size();
        result.joinable = joining_ || worker_.joinable();
        result.active_demands = demandCountLocked();
        result.pending_one_shots = oneShotCountLocked();
        result.idle = state_ == State::Running && result.active_demands == 0 && !receiving_;
        for (const auto &pair : entries_) {
            const Entry &entry = pair.second;
            result.driver_demands += entry.active_drivers;
            result.consumer_interests += entry.consumer_interests;
            result.handler_only_consumers += entry.handler_only_consumers;
            result.lifecycle_demands += entry.lifecycle_demands;
            result.watch_demands += entry.watch_demands;
            result.subscription_interests +=
                entry.subscription_generic + entry.subscription_handlers;
            result.one_shot_demands += entry.one_shot_pending ? 1 : 0;
            result.one_shot_demands += entry.one_shot_in_flight ? 1 : 0;
            for (const auto &request : entry.pending_requests)
                result.request_demands += request.second;
            result.generic_pending += entry.generic_pending->load(std::memory_order_relaxed);
        }
        result.dropped_overflow = generic_metrics_->dropped_overflow.load(
            std::memory_order_relaxed);
        result.dropped_expired = generic_metrics_->dropped_expired.load(
            std::memory_order_relaxed);
        result.dropped_subscription_overflow =
            subscription_metrics_->dropped_overflow.load(
                std::memory_order_relaxed);
        result.dropped_subscription_expired =
            subscription_metrics_->dropped_expired.load(
                std::memory_order_relaxed);
        return result;
    }

  private:
    struct Entry {
        std::uint64_t owner = 0;
        std::shared_ptr<Box> box;
        bool orphan = false, terminal = false, disposal_queued = false;
        std::shared_ptr<internal::Route> route;
        std::size_t active_drivers = 0, lifecycle_demands = 0;
        std::size_t watch_demands = 0;
        std::size_t consumer_interests = 0;
        std::size_t handler_only_consumers = 0;
        std::size_t subscription_generic = 0;
        std::size_t subscription_handlers = 0;
        std::map<std::string, unsigned> handler_types;
        std::map<std::int32_t, unsigned> handler_type_ids;
        std::map<std::string, std::int32_t> handler_type_id_by_name;
        bool one_shot_pending = false, one_shot_in_flight = false;
        std::map<std::uint64_t, std::size_t> pending_requests;
        std::map<std::uint64_t, ResponseClass> protected_requests;
        std::deque<std::weak_ptr<GenericTicket>> generic_fifo;
        std::shared_ptr<std::atomic<std::size_t>> generic_pending;
    };
    static void closeInternalLocked(Entry &entry, internal::LocalState state,
                                    bool terminal = false) noexcept
    {
        if (entry.route) entry.route->close(state, terminal, false);
    }
    static void erasePendingRequestLocked(Entry &entry, std::uint64_t request_id) noexcept
    {
        auto request = entry.pending_requests.find(request_id);
        if (request == entry.pending_requests.end()) return;
        if (--request->second == 0) entry.pending_requests.erase(request);
    }
    std::size_t demandCountLocked() const
    {
        std::size_t count = 0;
        for (const auto &pair : entries_) {
            const Entry &entry = pair.second;
            count += entry.active_drivers + entry.lifecycle_demands;
            count += entry.watch_demands;
            count += entry.route && entry.route->needsReceive() ? 1 : 0;
            count += entry.one_shot_pending ? 1 : 0;
            count += entry.one_shot_in_flight ? 1 : 0;
            for (const auto &request : entry.pending_requests)
                count += request.second;
        }
        return count;
    }
    std::size_t oneShotCountLocked() const
    {
        std::size_t count = 0;
        for (const auto &pair : entries_)
            count += pair.second.one_shot_pending ? 1 : 0;
        return count;
    }
    bool hasContinuousDemandLocked() const
    {
        for (const auto &pair : entries_) {
            const Entry &entry = pair.second;
            if (entry.active_drivers || entry.lifecycle_demands ||
                entry.watch_demands || (entry.route && entry.route->needsReceive()) ||
                !entry.pending_requests.empty())
                return true;
        }
        return false;
    }
    bool onlyWatchDemandLocked() const
    {
        bool watch = false;
        for (const auto &pair : entries_) {
            const Entry &entry = pair.second;
            if (entry.active_drivers || entry.lifecycle_demands ||
                entry.one_shot_pending || entry.one_shot_in_flight ||
                !entry.pending_requests.empty())
                return false;
            if (entry.watch_demands || (entry.route && entry.route->needsReceive())) watch = true;
        }
        return watch;
    }
    void clearDemandLocked(int id, Entry &entry) noexcept
    {
        clearDriverDemandLocked(id, entry);
        entry.lifecycle_demands = 0;
        entry.pending_requests.clear();
        entry.protected_requests.clear();
        entry.consumer_interests = 0;
        entry.handler_only_consumers = 0;
        entry.handler_types.clear();
        entry.handler_type_ids.clear();
        entry.handler_type_id_by_name.clear();
        entry.subscription_generic = 0;
        entry.subscription_handlers = 0;
        ++generation_;
        changed_.notify_all();
    }
    void clearDriverDemandLocked(int id, Entry &entry) noexcept
    {
        entry.active_drivers = 0;
        entry.one_shot_pending = false;
        entry.one_shot_in_flight = false;
        entry.watch_demands = 0;
        for (auto token = driver_tokens_.begin(); token != driver_tokens_.end();) {
            if (token->second == id) token = driver_tokens_.erase(token);
            else ++token;
        }
        for (auto token = watch_tokens_.begin(); token != watch_tokens_.end();) {
            if (token->second == id) token = watch_tokens_.erase(token);
            else ++token;
        }
        ++generation_;
        changed_.notify_all();
    }
    void completeOneShotLocked(int id) noexcept
    {
        auto found = entries_.find(id);
        if (found != entries_.end())
            found->second.one_shot_in_flight = false;
        ++generation_;
        changed_.notify_all();
    }
    void releaseDriver(std::uint64_t token) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto lease = driver_tokens_.find(token);
        if (lease == driver_tokens_.end()) return;
        auto entry = entries_.find(lease->second);
        if (entry != entries_.end() && entry->second.active_drivers)
            --entry->second.active_drivers;
        driver_tokens_.erase(lease);
        ++generation_;
        changed_.notify_all();
    }
    // Idempotent: forget/terminal/detach erase the token, so a later release
    // cannot underflow the demand count.
    void releaseWatch(std::uint64_t token) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto lease = watch_tokens_.find(token);
        if (lease == watch_tokens_.end()) return;
        auto entry = entries_.find(lease->second);
        if (entry != entries_.end() && entry->second.watch_demands)
            --entry->second.watch_demands;
        watch_tokens_.erase(lease);
        ++generation_;
        changed_.notify_all();
    }
    void accumulateRetiredLocked(const std::shared_ptr<Box> &box)
    {
        const auto value = box->stats();
        stats_.abandoned += value.abandoned;
        stats_.enqueued += value.enqueued;
        stats_.dequeued += value.dequeued;
        if (value.high_water > stats_.high_water)
            stats_.high_water = value.high_water;
    }
    std::chrono::steady_clock::time_point now() const
    {
        return hooks_.now ? hooks_.now() : std::chrono::steady_clock::now();
    }
    void pruneGenericLocked(Entry &entry, std::chrono::steady_clock::time_point current)
    {
        while (!entry.generic_fifo.empty()) {
            std::shared_ptr<GenericTicket> ticket = entry.generic_fifo.front().lock();
            if (ticket && ticket->active(current)) break;
            if (ticket) entry.box->eraseGeneric(ticket);
            entry.generic_fifo.pop_front();
        }
        compactGenericLocked(entry, current);
    }
    void compactGenericLocked(Entry &entry, std::chrono::steady_clock::time_point current)
    {
        const std::size_t threshold = generic_capacity_ >
                (std::numeric_limits<std::size_t>::max() - 1) / 2
            ? std::numeric_limits<std::size_t>::max()
            : generic_capacity_ * 2;
        if (entry.generic_fifo.size() <= threshold) return;

        // Consumed tickets may expire behind an older, still-pending ticket.
        // Compact in place so the metadata queue remains O(N), without a
        // second unbounded container or per-event vector allocations.
        auto output = entry.generic_fifo.begin();
        for (auto input = entry.generic_fifo.begin(); input != entry.generic_fifo.end(); ++input) {
            std::shared_ptr<GenericTicket> ticket = input->lock();
            if (ticket && ticket->active(current)) {
                if (output != input) *output = *input;
                ++output;
            } else if (ticket) {
                entry.box->eraseGeneric(ticket);
            }
        }
        entry.generic_fifo.erase(output, entry.generic_fifo.end());
    }
    void addGenericLocked(Entry &entry, Envelope<Value> &item,
                          std::chrono::steady_clock::time_point current,
                          const std::shared_ptr<GenericBufferMetrics> &metrics)
    {
        pruneGenericLocked(entry, current);
        if (entry.generic_pending->load(std::memory_order_relaxed) >= generic_capacity_) {
            while (!entry.generic_fifo.empty()) {
                std::shared_ptr<GenericTicket> oldest = entry.generic_fifo.front().lock();
                entry.generic_fifo.pop_front();
                if (!oldest || !oldest->active(current)) {
                    if (oldest) entry.box->eraseGeneric(oldest);
                    continue;
                }
                oldest->retire(GenericTicket::DropReason::Overflow);
                entry.box->eraseGeneric(oldest);
                break;
            }
        }
        item.generic_ticket = std::make_shared<GenericTicket>(
            item.acquired_at, generic_ttl_, metrics, entry.generic_pending);
        entry.generic_fifo.push_back(item.generic_ticket);
    }
    static Runtime *&activeWorkerRuntime() noexcept
    {
        static thread_local Runtime *runtime = nullptr;
        return runtime;
    }
    void startLocked()
    {
        if (state_ == State::Failed)
            throw std::runtime_error(failureMessage(failure_));
        if (state_ == State::Running || entries_.empty())
            return;
        if (worker_.joinable() || joining_)
            throw std::logic_error("receiver generation not joined");
        stop_.store(false);
        worker_ = std::thread(&Runtime::run, this);
        state_ = State::Running;
        ++stats_.generation;
    }
    void requestStopLocked()
    {
        stop_.store(true);
        disposals_.clear();
        for (auto &entry : entries_) entry.second.disposal_queued = false;
        if (state_ == State::Running)
            state_ = State::Stopping;
        // A stopped generation cannot service persistent demand: drop every
        // watch lease so no residual demand or statistic survives shutdown.
        watch_tokens_.clear();
        for (auto &pair : entries_)
            pair.second.watch_demands = 0;
        changed_.notify_all();
    }
    void reapLocked(std::unique_lock<std::mutex> &lock)
    {
        // Check the cached identity before waiting on another coordinator's
        // ticket. The worker cannot wait for a join that is waiting for it.
        if (activeWorkerRuntime() == this)
            throw std::logic_error("receiver self join forbidden");
        while (joining_)
            changed_.wait(lock, [this] { return !joining_; });
        if (state_ != State::Stopping && state_ != State::Failed)
            return;
        if (!worker_.joinable())
            return;
        joining_ = true; // exclusive ticket; thread object untouched by other coordinators
        lock.unlock();
        try {
            worker_.join();
        } catch (...) {
            lock.lock();
            joining_ = false;
            changed_.notify_all();
            throw;
        }
        lock.lock();
        joining_ = false;
        if (state_ != State::Failed)
            state_ = State::Stopped;
        changed_.notify_all();
    }
    void publish(Envelope<Value> item,
                 const std::set<int> &generic_interests_at_receive_start)
    {
        std::shared_ptr<Box> box;
        std::shared_ptr<internal::Route> route;
        const int id = item.client;
        const bool terminal = item.terminal;
        const std::uint64_t request_id = item.request_id;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.received;
            item.sequence = ++sequence_;
            const auto found = entries_.find(id);
            if (found == entries_.end()) {
                if (known_ids_.contains(id) || internal::isInternalId(request_id)) {
                    ++stats_.abandoned;
                    return;
                }
                throw std::logic_error("unknown receiver client");
            }
            if (found->second.terminal) {
                ++stats_.abandoned;
                return;
            }
            box = found->second.box;
            route = found->second.route;
        }
        // Hooks may synchronize or fail, so run them outside the registry lock.
        // Demand and ownership are revalidated before the mailbox commit below.
        if (hooks_.before_publish)
            hooks_.before_publish(item);
        if (internal::isInternalId(request_id)) {
            std::size_t limit = 0;
            if (route && route->replyLimit(request_id, limit)) {
                internal::Reply reply;
                try {
                    reply = source_->projectReply(item, limit);
                } catch (...) {}
                route->settle(request_id, internal::Outcome::Completed, std::move(reply));
            }
            // Even mismatched or duplicate internal IDs cannot escape to Lua.
            return;
        }
        if (route && !terminal && request_id == 0) {
            internal::Update update;
            update.backend_received = item.backend_received;
            update.received = item.acquired_at;
            try {
                if (source_->projectUpdate(item, *route, update))
                    route->publish(std::move(update));
            } catch (...) {
                route->close(internal::LocalState::Failed);
            }
        }
        bool published = false;
        std::shared_ptr<ReadinessSink> sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sink = sink_;
            // Retention linearizes with demand changes under mutex_. Publish
            // uses the documented registry -> mailbox lock order so a release
            // cannot slip between this decision and queue ownership transfer.
            auto found = entries_.find(id);
            if (found == entries_.end()) {
                if (known_ids_.contains(id)) {
                    ++stats_.abandoned;
                } else {
                    throw std::logic_error("unknown receiver client");
                }
            } else if (found->second.terminal) {
                ++stats_.abandoned;
            } else {
                Entry &entry = found->second;
                const bool driver_active = entry.active_drivers != 0 ||
                    entry.one_shot_pending || entry.one_shot_in_flight;
                ResponseClass response_class = ResponseClass::GenericRaw;
                const auto protected_request = entry.protected_requests.find(request_id);
                if (terminal || (protected_request != entry.protected_requests.end() &&
                                 protected_request->second == ResponseClass::Lifecycle)) {
                    response_class = ResponseClass::Lifecycle;
                    ++stats_.lifecycle_objects;
                } else if (protected_request != entry.protected_requests.end()) {
                    response_class = ResponseClass::ManagedProtected;
                    ++stats_.managed_protected;
                } else if (request_id) {
                    ++stats_.generic_raw;
                    if (entry.pending_requests.count(request_id) == 0)
                        ++stats_.unknown_correlated;
                }
                item.response_class = response_class;
                const bool generic_consumer = entry.consumer_interests != 0 ||
                    (!entry.orphan &&
                     generic_interests_at_receive_start.count(id) != 0);
                const bool handler_consumer = entry.handler_only_consumers != 0;
                const bool subscription_generic = entry.subscription_generic != 0;
                const bool subscription_handler = entry.subscription_handlers != 0;
                bool handler_registered = false;
                if (!item.event_type.empty()) {
                    handler_registered =
                        entry.handler_types.find(item.event_type) !=
                        entry.handler_types.end();
                } else if (item.event_type_id == 0) {
                    // A genuinely untyped envelope keeps the old behaviour for
                    // an empty-name registration; a numerically classified one
                    // must not match it.
                    handler_registered =
                        entry.handler_types.find(std::string()) !=
                        entry.handler_types.end();
                }
                if (!handler_registered && item.event_type_id != 0)
                    handler_registered =
                        entry.handler_type_ids.find(item.event_type_id) !=
                        entry.handler_type_ids.end();
                const bool typed_event =
                    !item.event_type.empty() || item.event_type_id != 0;
                const bool selected_handler_update =
                    (handler_consumer || subscription_handler) && handler_registered;
                // A traditional consumer (receive/poll/loop/on) always keeps its
                // v0.5.1 retention. Subscription policy applies only when it is
                // the sole interest on this client.
                const bool traditional = driver_active || generic_consumer ||
                    handler_consumer || entry.lifecycle_demands != 0;
                const bool subscription_only = !traditional &&
                    (subscription_generic || subscription_handler);
                const bool unsolicited = request_id == 0 && !terminal;
                const bool handler_filter =
                    (handler_consumer ||
                     (subscription_only && subscription_handler && !subscription_generic)) &&
                    !generic_consumer && !subscription_generic &&
                    typed_event && !selected_handler_update &&
                    !request_id && !terminal &&
                    entry.lifecycle_demands == 0;
                // A type registered with on() is retained even when no driver or
                // consumer is active: another demand can keep the shared worker
                // reading, and a gap between driving calls must not lose the
                // update. The handler-only prefilter above still applies.
                const bool handler_retained_update =
                    !selected_handler_update && handler_registered && unsolicited;
                const bool preserve = request_id != 0 || terminal ||
                    entry.lifecycle_demands != 0 || driver_active ||
                    generic_consumer || selected_handler_update ||
                    handler_retained_update ||
                    (subscription_only && subscription_generic && unsolicited);
                if (handler_filter) {
                    ++stats_.dropped_unsolicited;
                    ++stats_.dropped_by_handler_filter;
                } else if (!preserve) {
                    ++stats_.dropped_unsolicited;
                } else {
                    const bool generic_update = request_id == 0 && !terminal &&
                        entry.lifecycle_demands == 0 &&
                        (generic_consumer || (driver_active && !handler_consumer)) &&
                        !selected_handler_update;
                    const bool subscription_update = subscription_only &&
                        unsolicited &&
                        (subscription_generic ||
                         (subscription_handler && handler_registered));
                    const bool generic_raw = request_id != 0 &&
                        response_class == ResponseClass::GenericRaw;
                    if (generic_update || subscription_update || generic_raw) {
                        if (item.acquired_at == std::chrono::steady_clock::time_point())
                            item.acquired_at = now();
                        addGenericLocked(entry, item, now(),
                            subscription_update ? subscription_metrics_
                                                : generic_metrics_);
                    }
                    box = entry.box;
                    box->publish(std::move(item));
                    ++stats_.published;
                    published = true;
                    if (request_id)
                        erasePendingRequestLocked(entry, request_id);
                    if (request_id)
                        entry.protected_requests.erase(request_id);
                    if (terminal) {
                        entry.terminal = true;
                        closeInternalLocked(entry, internal::LocalState::TransportTerminal, true);
                        clearDemandLocked(id, entry);
                        box->terminal();
                        if (entry.orphan) {
                            accumulateRetiredLocked(box);
                            entries_.erase(found);
                        }
                    }
                }
            }
            ++generation_;
            changed_.notify_all();
        }
        // State first, ring after the lock: the sink never runs under mutex_.
        if (published && sink) sink->ringClient(id);
        if (published && hooks_.after_publish)
            hooks_.after_publish();
    }
    void fail(Failure failure) noexcept
    {
        // No strings, envelope allocations or user callbacks on this path.
        std::shared_ptr<ReadinessSink> sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sink = sink_;
            if (failure_ == Failure::None) {
                failure_ = failure;
                ++stats_.failures;
            }
            state_ = State::Failed;
            stop_.store(true);
            disposals_.clear();
            receiving_ = false;
            // Failure is terminal for every lease; later releases become no-ops.
            watch_tokens_.clear();
            for (auto &pair : entries_) {
                pair.second.watch_demands = 0;
                pair.second.subscription_generic = 0;
                pair.second.subscription_handlers = 0;
                closeInternalLocked(pair.second, internal::LocalState::Failed);
                pair.second.box->fail(failure_);
            }
            changed_.notify_all();
        }
        // Every owner is affected: state is already visible to a re-check.
        if (sink) sink->broadcast();
    }
    void run() noexcept
    {
        activeWorkerRuntime() = this;
        Failure stage = Failure::Source;
        try {
            while (!stop_.load()) {
                const auto started = std::chrono::steady_clock::now();
                Envelope<Value> item;
                std::set<int> generic_interests_at_receive_start;
                int one_shot_client = 0;
                bool one_shot_claimed = false;
                std::chrono::milliseconds receive_timeout = timeout_;
                std::uint64_t observed_generation = 0;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    changed_.wait(lock, [this] {
                        return stop_.load() || !disposals_.empty() || demandCountLocked() != 0;
                    });
                    if (stop_.load()) break;
                    if (!disposals_.empty()) {
                        auto disposal = std::move(disposals_.front());
                        disposals_.pop_front();
                        auto found = entries_.find(disposal.first);
                        if (found != entries_.end()) found->second.disposal_queued = false;
                        lock.unlock();
                        try {
                            disposal.second();
                        } catch (...) {
                            // The finalizer retains its bounded terminal wait.
                            // This client's send failure must not stop receive for peers.
                        }
                        continue;
                    }
                    observed_generation = generation_;
                    const bool continuous = hasContinuousDemandLocked();
                    if (!continuous)
                        receive_timeout = std::chrono::milliseconds(0);
                    for (const auto &pair : entries_) {
                        if (pair.second.consumer_interests != 0)
                            generic_interests_at_receive_start.insert(pair.first);
                    }
                    for (auto &pair : entries_) {
                        if (pair.second.one_shot_pending) {
                            one_shot_client = pair.first;
                            one_shot_claimed = true;
                            pair.second.one_shot_pending = false;
                            pair.second.one_shot_in_flight = true;
                            break;
                        }
                    }
                    if (onlyWatchDemandLocked())
                        ++stats_.watch_receive_calls;
                    receiving_ = true;
                    ++stats_.receive_calls;
                }
                stage = Failure::Source;
                const bool received = source_->receive(receive_timeout, item);
                if (!received) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ++stats_.empty_receive_calls;
                    receiving_ = false;
                    if (one_shot_claimed)
                        completeOneShotLocked(one_shot_client);
                    changed_.notify_all();
                }
                if (received) {
                    stage = Failure::Routing;
                    item.acquired_at = now();
                    const int id = item.client;
                    const bool terminal = item.terminal;
                    publish(std::move(item), generic_interests_at_receive_start);
                    if (terminal)
                        source_->terminalPublished(id);
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        receiving_ = false;
                        if (one_shot_claimed)
                            completeOneShotLocked(one_shot_client);
                        changed_.notify_all();
                    }
                } else if (receive_timeout.count() > 0 &&
                           std::chrono::steady_clock::now() < started + receive_timeout) {
                    std::unique_lock<std::mutex> lock(mutex_);
                    changed_.wait_until(lock, started + receive_timeout, [this, observed_generation] {
                        return stop_.load() || generation_ != observed_generation;
                    });
                }
            }
        } catch (const std::bad_alloc &) {
            fail(Failure::OutOfMemory);
            source_->cleanupAfterFailure(timeout_);
        } catch (...) {
            fail(stage);
            source_->cleanupAfterFailure(timeout_);
        }
        activeWorkerRuntime() = nullptr;
        changed_.notify_all();
    }
    std::shared_ptr<Source<Value>> source_;
    std::chrono::milliseconds timeout_;
    Hooks hooks_;
    const std::size_t generic_capacity_;
    const std::chrono::seconds generic_ttl_;
    std::shared_ptr<GenericBufferMetrics> generic_metrics_;
    std::shared_ptr<GenericBufferMetrics> subscription_metrics_;
    mutable std::mutex mutex_;
    std::atomic<bool> capture_internal_timing_{false};
    std::uint64_t next_internal_id_ = internal::firstRequestId;
    std::shared_ptr<internal::Budget> internal_budget_;
    std::condition_variable changed_;
    std::map<int, Entry> entries_;
    std::deque<std::pair<int, std::function<void()>>> disposals_;
    std::map<std::uint64_t, int> driver_tokens_;
    std::map<std::uint64_t, int> watch_tokens_;
    std::shared_ptr<ReadinessSink> sink_;
    IdentityHistory known_ids_;
    std::set<std::uint64_t> owners_;
    std::thread worker_;
    std::atomic<bool> stop_{false};
    bool joining_ = false;
    State state_ = State::Stopped;
    Failure failure_ = Failure::None;
    std::uint64_t next_owner_ = 0, sequence_ = 0, generation_ = 0, next_demand_token_ = 0;
    std::uint64_t next_watch_token_ = 0;
    bool receiving_ = false;
    RuntimeStats stats_;
};

} // namespace receiver
} // namespace tdlua
