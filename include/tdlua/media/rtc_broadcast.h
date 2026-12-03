// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "tdlua/media/rtc_crypto.h"
#include <string_view>

namespace tdlua::media {

class BroadcastSource final : public std::enable_shared_from_this<BroadcastSource> {
public:
    using Clock = internal::Waiter::Clock;
    enum class Status { Ready, NotReady, Resync };
    struct Part {
        Status status = Status::NotReady;
        std::int64_t timestamp = 0, edge = 0;
        std::string bytes;
    };
    using Cancel = std::shared_ptr<std::atomic<bool>>;
    using Complete = std::function<void(Part)>;
    struct Stats {
        std::uint64_t requests = 0, completed = 0, edges = 0, segments = 0, not_ready = 0,
            resync = 0, invalid = 0, timed_out = 0, refused = 0, cancelled = 0,
            bytes = 0, largest = 0, total_us = 0, max_us = 0, json_decode_us = 0, json_decode_max_us = 0;
        std::int64_t first_edge_ms = -1, first_part_ms = -1, last_part_ms = -1;
        std::size_t queued = 0;
        internal::Route::ScopeUsage transport{};
    };
    using Event = std::function<void(bool fatal)>;

    BroadcastSource(const std::shared_ptr<internal::Route> &, RtcSend, int call, Event);
    Cancel request(std::int64_t timestamp, Complete);
    void stop();
    bool drained() const;
    Stats stats() const;

private:
    struct Job;
    void send(const std::shared_ptr<Job> &);
    void complete(const std::shared_ptr<Job> &, const internal::Waiter &);
    void finish(const std::shared_ptr<Job> &, Part);
    void fail();
    void scheduleFailure(const std::shared_ptr<internal::Route> &route);
    const std::weak_ptr<internal::Route> route_;
    const internal::Route::Resource scope_;
    const RtcSend send_;
    const int call_;
    const Event event_;
    const Clock::time_point started_ = Clock::now();
    std::atomic<bool> stopped_{false}, fault_pending_{false};
    std::atomic<std::size_t> jobs_{0};
    std::atomic<std::uint64_t> refused_{0};
    // Scheduling and failure streaks belong to the I1 executor.
    Clock::time_point next_{};
    std::map<const Job *, internal::Route::Resource> deadlines_;
    unsigned invalid_streak_ = 0, error_streak_ = 0, not_ready_streak_ = 0;
    mutable std::mutex stats_mutex_;
    Stats stats_;
};

bool validUnifiedPart(std::string_view bytes);

} // namespace tdlua::media
