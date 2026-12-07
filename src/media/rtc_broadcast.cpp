// SPDX-License-Identifier: BSD-3-Clause
#include "tdlua/media/rtc_broadcast.h"

namespace tdlua::media {
namespace in = internal;
using namespace std::chrono_literals;

bool validUnifiedPart(std::string_view bytes)
{
    if (bytes.size() > max_stream_part) return false;
    const auto word = [&]() -> std::uint32_t {
        if (bytes.size() < 4) throw std::out_of_range("broadcast word");
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) value |= std::uint32_t(std::uint8_t(bytes[i])) << (8 * i);
        bytes.remove_prefix(4);
        return value;
    };
    const auto field = [&] {
        if (bytes.empty()) throw std::out_of_range("broadcast field");
        const auto size = std::uint8_t(bytes.front());
        const auto padded = (std::size_t(size) + 4) & ~std::size_t(3);
        if (size >= 254 || bytes.size() < padded) throw std::out_of_range("broadcast field length");
        const auto text = bytes.substr(1, size);
        bytes.remove_prefix(padded);
        return text;
    };
    try {
        if (word() != 0xa12e810d) return false;
        const auto format = field();
        if (format != "mov" && format != "mp4" && format != "mov,mp4,m4a,3gp,3g2,mj2") return false;
        word(); // active mask
        if (word() != 1) return false;
        const auto offset = word();
        field(); // source endpoint
        const auto rotation = word();
        word(); // extra
        if (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270) return false;
        if (offset > bytes.size() || bytes.size() - offset < 8) return false;
        bytes.remove_prefix(offset);
        // Reject malformed leading ISO BMFF box lengths before demuxing.
        const auto size = std::uint32_t(std::uint8_t(bytes[0])) << 24 |
                          std::uint32_t(std::uint8_t(bytes[1])) << 16 |
                          std::uint32_t(std::uint8_t(bytes[2])) << 8 |
                          std::uint8_t(bytes[3]);
        return size >= 8 && size <= bytes.size();
    } catch (const std::out_of_range &) {
        return false;
    }
}

struct BroadcastSource::Job {
    Job(std::weak_ptr<BroadcastSource> source, std::int64_t time, Cancel token, Complete done)
        : owner(std::move(source)), timestamp(time), cancelled(std::move(token)), deliver(std::move(done)) {}
    std::weak_ptr<BroadcastSource> owner;
    std::int64_t timestamp;
    Cancel cancelled;
    Complete deliver;
    in::Route::Resource deadline;
    Clock::time_point sent{};
    ~Job() { if (auto source = owner.lock()) --source->jobs_; }
};

BroadcastSource::BroadcastSource(const std::shared_ptr<in::Route> &route, RtcSend send, int call, Event event)
    : route_(route), scope_(route->resource()), send_(std::move(send)), call_(call), event_(std::move(event))
{}

BroadcastSource::Cancel BroadcastSource::request(std::int64_t timestamp, Complete deliver)
{
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    auto route = route_.lock();
    if (stopped_ || fault_pending_ || !route) return cancelled;
    if (jobs_.fetch_add(1) >= 12) {
        --jobs_;
        ++refused_;
        scheduleFailure(route);
        return cancelled;
    }
    std::shared_ptr<Job> job;
    try {
        job = std::make_shared<Job>(weak_from_this(), timestamp, cancelled, std::move(deliver));
        if (route->post(scope_, [weak = weak_from_this(), job] {
                if (auto source = weak.lock()) source->send(job);
            })) return cancelled;
    } catch (...) {
        if (!job) --jobs_;
    }
    if (!stopped_) scheduleFailure(route);
    return cancelled;
}

void BroadcastSource::send(const std::shared_ptr<Job> &job)
{
    if (stopped_) return;
    if (job->timestamp < 0) { fail(); return; }
    if (*job->cancelled) {
        std::lock_guard lock(stats_mutex_);
        ++stats_.cancelled;
        return;
    }
    auto route = route_.lock();
    if (!route) return;
    const auto now = Clock::now();
    if (now < next_) {
        if (!route->postAt(scope_, next_, [weak = weak_from_this(), job] {
                if (auto source = weak.lock()) source->send(job);
            })) fail();
        return;
    }
    next_ = now + 125ms;
    job->sent = now;
    const bool part = job->timestamp != 0;
    RtcRequest request{part ? RtcRequest::Op::StreamPart : RtcRequest::Op::StreamEdge};
    request.call_id = call_;
    request.time_offset = job->timestamp;
    auto waiter = send_(route, scope_, request, part ? max_stream_part : 1024,
        [weak = weak_from_this(), job](const in::Waiter &reply) {
            if (auto source = weak.lock()) source->complete(job, reply);
        });
    if (!waiter) {
        ++refused_;
        finish(job, {Status::NotReady, job->timestamp});
        return;
    }
    {
        std::lock_guard lock(stats_mutex_);
        ++stats_.requests;
    }
    job->deadline = route->resource();
    deadlines_[job.get()] = job->deadline;
    if (!route->postAt(job->deadline, now + 8s, [weak = weak_from_this(), job] {
        auto source = weak.lock();
        if (!source || source->stopped_) return;
        {
            std::lock_guard lock(source->stats_mutex_);
            ++source->stats_.timed_out;
        }
        // A stalled transport stays charged. Stop the participation instead
        // of retrying against an indefinitely saturated lane.
        job->deliver = {};
        source->fail();
    })) fail();
}

void BroadcastSource::finish(const std::shared_ptr<Job> &job, Part part)
{
    if (!stopped_ && !*job->cancelled && job->deliver)
        std::exchange(job->deliver, {})(std::move(part));
}

void BroadcastSource::complete(const std::shared_ptr<Job> &job, const in::Waiter &waiter)
{
    if (auto route = route_.lock()) route->revoke(job->deadline);
    deadlines_.erase(job.get());
    if (stopped_) return;
    const auto now = Clock::now();
    {
        std::lock_guard lock(stats_mutex_);
        ++stats_.completed;
        const auto finished = waiter.completedAt();
        if (finished >= job->sent) {
            const auto us = std::uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(finished - job->sent).count());
            stats_.total_us += us;
            stats_.max_us = std::max(stats_.max_us, us);
        }
        if (*job->cancelled) ++stats_.cancelled;
    }
    if (*job->cancelled || !job->deliver) return;

    auto reply = waiter.takeReply();
    Part part{Status::NotReady, job->timestamp};
    bool progress = false, fatal = false;
    if (waiter.outcome() == in::Outcome::Completed && reply.kind == in::ReplyKind::Error) {
        fatal = reply.number == 429 || reply.text.starts_with("FLOOD_WAIT") ||
            reply.text == "GROUPCALL_JOIN_MISSING" || reply.text == "GROUPCALL_FORBIDDEN" ||
            reply.text == "GROUPCALL_INVALID";
        if (!fatal && reply.text != "TIME_TOO_BIG") {
            if (job->timestamp) part.status = Status::Resync;
            next_ = std::max(next_, now + 500ms);
            if (reply.text != "TIME_TOO_SMALL") fatal = ++error_streak_ >= 4;
        }
    } else if (!part.timestamp && reply.kind == in::ReplyKind::StreamEdge && reply.number > 0 &&
               reply.number < 9007199254740992LL) {
        part.edge = reply.number;
        std::lock_guard lock(stats_mutex_);
        if (stats_.edges++ == 0) {
            stats_.first_edge_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - started_).count();
            progress = true;
        }
    } else if (part.timestamp && reply.kind == in::ReplyKind::Bytes && validUnifiedPart(reply.text)) {
        const auto size = reply.text.size();
        part.bytes = std::move(reply.text);
        part.status = Status::Ready;
        invalid_streak_ = error_streak_ = not_ready_streak_ = 0;
        std::lock_guard lock(stats_mutex_);
        stats_.bytes += size;
        stats_.json_decode_us += reply.decode_us;
        stats_.json_decode_max_us = std::max(stats_.json_decode_max_us, reply.decode_us);
        stats_.last_part_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - started_).count();
        stats_.largest = std::max(stats_.largest, std::uint64_t(size));
        if (stats_.segments++ == 0) {
            stats_.first_part_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - started_).count();
            progress = true;
        }
    } else if (part.timestamp && (reply.kind == in::ReplyKind::Bytes || reply.kind == in::ReplyKind::Oversize)) {
        fatal = ++invalid_streak_ >= 4;
        next_ = std::max(next_, now + 500ms);
        std::lock_guard lock(stats_mutex_);
        ++stats_.invalid;
    }
    if (fatal) { fail(); return; }
    if (!part.edge && part.status == Status::NotReady) {
        // Periodically re-acquire the edge when the publisher stalls. Unified
        // derives its new timestamp from TDLib, never from the local clock.
        next_ = std::max(next_, now + 250ms);
        if (part.timestamp && ++not_ready_streak_ >= 8) {
            part.status = Status::Resync;
            not_ready_streak_ = 0;
        }
        std::lock_guard lock(stats_mutex_);
        ++stats_.not_ready;
    }
    if (part.status == Status::Resync) {
        std::lock_guard lock(stats_mutex_);
        ++stats_.resync;
    }
    finish(job, std::move(part));
    if (progress) event_(false);
}

void BroadcastSource::scheduleFailure(const std::shared_ptr<in::Route> &route)
{
    if (fault_pending_.exchange(true)) return;
    try {
        if (route->post(scope_, [weak = weak_from_this()] {
                if (auto source = weak.lock(); source && !source->stopped_) source->fail();
            })) return;
    } catch (...) {}
    // A full ordinary queue must not turn a single Broadcast failure into
    // a client-wide failure. The bounded timer queue can carry this terminal
    // notification independently of ordinary update admission.
    try {
        if (route->postAt(scope_, Clock::now(), [weak = weak_from_this()] {
                if (auto source = weak.lock(); source && !source->stopped_) source->fail();
            })) return;
    } catch (...) {}
    if (!stopped_) route->close(in::LocalState::Overflow);
}

void BroadcastSource::fail()
{
    stop();
    event_(true);
}

void BroadcastSource::stop()
{
    if (stopped_.exchange(true)) return;
    if (auto route = route_.lock()) {
        route->revoke(scope_);
        for (const auto &[job, deadline] : deadlines_) route->revoke(deadline);
    }
    deadlines_.clear();
}

bool BroadcastSource::drained() const
{
    auto route = route_.lock();
    return jobs_ == 0 && (!route || !route->hasPending(scope_));
}

BroadcastSource::Stats BroadcastSource::stats() const
{
    std::lock_guard lock(stats_mutex_);
    auto copy = stats_;
    copy.refused = refused_;
    copy.queued = jobs_;
    if (auto route = route_.lock()) copy.transport = route->usage(scope_);
    return copy;
}

} // namespace tdlua::media
