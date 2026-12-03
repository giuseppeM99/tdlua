// SPDX-License-Identifier: BSD-3-Clause
#include "tdlua/media/rtc_crypto.h"

namespace tdlua::media {
namespace in = internal;

bool ConferenceCrypto::availableLocked() const
{
    return enabled_ && !invalid_ && id_ > 0 && std::binary_search(members_.begin(), members_.end(), self_);
}

void ConferenceCrypto::bind(int id)
{
    std::lock_guard lock(mutex_);
    id_ = id;
}

void ConferenceCrypto::enable()
{
    std::lock_guard lock(mutex_);
    enabled_ = true;
}

void ConferenceCrypto::recordDispatch(std::uint64_t us)
{
    std::lock_guard lock(mutex_);
    ++stats_.dispatch_count;
    stats_.dispatch_us += us;
    stats_.max_dispatch_us = std::max(stats_.max_dispatch_us, us);
}

void ConferenceCrypto::revokeWaitersLocked()
{
    ++generation_;
    for (const auto &waiter : waiting_)
        if (waiter) waiter->cancel();
}

void ConferenceCrypto::update(Members members)
{
    std::sort(members.begin(), members.end());
    if (members.size() > max_members || (!members.empty() && members.front() <= 0))
        members.clear();
    members.erase(std::unique(members.begin(), members.end()), members.end());
    std::lock_guard lock(mutex_);
    if (members == members_) return;
    members_ = std::move(members);
    ++stats_.membership_updates;
    revokeWaitersLocked();
}

void ConferenceCrypto::invalidate()
{
    {
        std::lock_guard lock(mutex_);
        if (invalid_) return;
        invalid_ = true;
        revokeWaitersLocked();
    }
    if (auto route = route_.lock()) route->revoke(scope_);
}

bool ConferenceCrypto::available() const
{
    std::lock_guard lock(mutex_);
    return availableLocked();
}

bool ConferenceCrypto::allows(std::int64_t user) const
{
    std::lock_guard lock(mutex_);
    return availableLocked() && std::binary_search(members_.begin(), members_.end(), user);
}

bool ConferenceCrypto::drained() const
{
    std::lock_guard lock(mutex_);
    auto route = route_.lock();
    return active_ == 0 && (!route || !route->hasPending(scope_));
}

ConferenceCrypto::Stats ConferenceCrypto::stats() const
{
    std::lock_guard lock(mutex_);
    auto snapshot = stats_;
    snapshot.available = availableLocked();
    snapshot.members = members_.size();
    if (const auto route = route_.lock()) snapshot.transport = route->usage(scope_);
    return snapshot;
}

std::vector<std::uint8_t> ConferenceCrypto::transform(const std::vector<std::uint8_t> &data,
                                                      std::int64_t sender, bool encrypt, int prefix)
{
    using Clock = in::Waiter::Clock;
    const auto start = Clock::now(), deadline = start + std::chrono::milliseconds(12);
    std::unique_lock lock(mutex_);
    if (!availableLocked() || (!encrypt && !std::binary_search(members_.begin(), members_.end(), sender)) ||
        data.empty() || data.size() > max_crypto_frame || prefix < 0 || prefix >= 65536 ||
        std::size_t(prefix) > data.size() || (!encrypt && prefix != 0)) {
        ++stats_.invalidated;
        return {};
    }
    if (active_ >= waiting_.size()) {
        ++stats_.rejected;
        return {};
    }
    const auto generation = generation_;
    const auto id = id_;
    ++active_;
    lock.unlock();

    std::shared_ptr<in::Waiter> waiter;
    try {
        RtcRequest request{encrypt ? RtcRequest::Op::Encrypt : RtcRequest::Op::Decrypt};
        request.call_id = id;
        request.user = sender;
        request.prefix = prefix;
        request.payload.assign(reinterpret_cast<const char *>(data.data()), data.size());
        const auto limit = data.size() + (encrypt ? 8192 : 0);
        if (auto route = route_.lock()) waiter = send_(route, scope_, request, limit, {});
    } catch (...) {} // A failed admission drops the frame.

    lock.lock();
    if (generation != generation_) {
        if (waiter) waiter->cancel();
        --active_;
        ++stats_.invalidated;
        return {};
    }
    if (!waiter) {
        --active_;
        ++stats_.rejected;
        return {};
    }
    const auto slot = std::find(waiting_.begin(), waiting_.end(), nullptr);
    *slot = waiter;
    lock.unlock();

    const auto outcome = waiter->waitUntil(deadline);
    const auto resumed = Clock::now();
    lock.lock();
    slot->reset();
    --active_;
    if (generation != generation_ || outcome == in::Outcome::Revoked) {
        ++stats_.invalidated;
        return {};
    }
    if (outcome == in::Outcome::Timeout || Clock::now() > deadline) {
        ++stats_.timeouts;
        return {};
    }
    if (outcome != in::Outcome::Completed) {
        ++stats_.errors;
        return {};
    }
    auto reply = waiter->takeReply();
    if (reply.kind != in::ReplyKind::Bytes || reply.text.empty()) {
        ++stats_.errors;
        return {};
    }
    try {
        std::vector<std::uint8_t> result(reply.text.begin(), reply.text.end());
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
        if (Clock::now() > deadline) {
            ++stats_.timeouts;
            return {};
        }
        ++(encrypt ? stats_.encrypted : stats_.decrypted);
        const auto completed = waiter->completedAt();
        stats_.completion_us += std::chrono::duration_cast<std::chrono::microseconds>(completed - start).count();
        stats_.resume_us += std::chrono::duration_cast<std::chrono::microseconds>(resumed - completed).count();
        stats_.max_us = std::max(stats_.max_us, std::uint64_t(us));
        ++stats_.latency[std::min(std::size_t(us / 100), stats_.latency.size() - 1)];
        return result;
    } catch (...) {
        ++stats_.errors;
        return {};
    }
}

} // namespace tdlua::media
