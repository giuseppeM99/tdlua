// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "tdlua/common/internal_route.h"
#include "tdlua/media/rtc_engine.h"

namespace tdlua::media {

using RtcSend = std::function<std::shared_ptr<internal::Waiter>(const std::shared_ptr<internal::Route> &,
    const internal::Route::Resource &, const RtcRequest &, std::size_t, internal::Route::Continuation)>;

class ConferenceCrypto final {
public:
    using Members = std::vector<std::int64_t>;
    struct Stats {
        std::uint64_t encrypted = 0, decrypted = 0, rejected = 0, timeouts = 0, errors = 0, invalidated = 0;
        std::uint64_t membership_updates = 0, max_us = 0;
        std::uint64_t completion_us = 0, resume_us = 0, dispatch_us = 0, max_dispatch_us = 0, dispatch_count = 0;
        std::array<std::uint64_t, 120> latency{}; // Bins of 100 microseconds.
        std::size_t members = 0;
        bool available = false;
        internal::Route::ScopeUsage transport{};
    };

    ConferenceCrypto(std::shared_ptr<internal::Route> route, RtcSend send, std::int64_t user)
        : route_(route), scope_(route->resource()), send_(std::move(send)), self_(user) {}
    void bind(int id);
    void update(Members members);
    void enable();
    void recordDispatch(std::uint64_t us);
    void invalidate();
    bool available() const;
    bool allows(std::int64_t user) const;
    bool drained() const;
    Stats stats() const;
    std::vector<std::uint8_t> transform(const std::vector<std::uint8_t> &, std::int64_t, bool, int);

private:
    bool availableLocked() const;
    void revokeWaitersLocked();
    const std::weak_ptr<internal::Route> route_;
    const internal::Route::Resource scope_;
    const RtcSend send_;
    const std::int64_t self_;
    mutable std::mutex mutex_;
    int id_ = 0;
    bool enabled_ = false, invalid_ = false;
    std::uint64_t generation_ = 0;
    Members members_;
    // Live waiters only. Timed out requests stay charged at the I1 transport.
    std::array<std::shared_ptr<internal::Waiter>, 12> waiting_{};
    std::size_t active_ = 0;
    Stats stats_;
};

} // namespace tdlua::media
