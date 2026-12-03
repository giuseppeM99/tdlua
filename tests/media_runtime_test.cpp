// SPDX-License-Identifier: BSD-3-Clause
#include "tdlua/media/runtime.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace tdlua::media;
using namespace std::chrono_literals;

#ifdef TDLUA_TESTING
namespace tdlua::media {
struct TrackTestProbe {
    static Track::Access contention(Track &track) {
        Track::Access result;
        std::lock_guard lock(track.mutex_);
        std::thread media([&] { result = track.tryEndpoint(); });
        media.join();
        return result;
    }
};
}
#endif

namespace {
void check(bool value, const char *description)
{
    if (!value) throw std::runtime_error(description);
}

void feed(Endpoint &endpoint, unsigned byte)
{
    auto frame = endpoint.reserve(960);
    check(bool(frame), "reserve");
    frame->data[0] = byte;
    frame->bytes = 960;
    endpoint.push(frame);
}
void accounting()
{
    auto budget = std::make_shared<Budget>(10 * (960 + sizeof(Frame)));
    Options options;
    options.direction = Direction::Sink;
    options.capacity = 2;
    auto first = std::make_shared<Endpoint>(options);
    check(first->acquire(budget), "acquire once");
    feed(*first, 1);
    auto lease = first->pull();
    feed(*first, 2);
    feed(*first, 3);
    feed(*first, 4);
    check(first->stats().drops == 1 && first->stats().dropped_bytes == 960, "oldest-only eviction");
    check(lease->data[0] == 1 && first->pull()->sequence == 3, "held frame remains intact");
    check(first->stats().discontinuities == 1, "sequence gap remains visible at consumption");
    first->close();
    check(budget->used() == lease->charged, "held bytes tracked after close");
    lease.reset();
    check(!budget->used(), "returned bytes");
    options.policy = Policy::Integrity;
    auto recording = std::make_shared<Endpoint>(options);
    check(recording->acquire(budget), "recording attach");
    feed(*recording, 1);
    feed(*recording, 2);
    feed(*recording, 3);
    check(recording->state() == State::Failed && recording->error() == "overflow",
          "recording overflow is explicit");
    check(!budget->used(), "failed endpoint retires queued credits");
    auto small = std::make_shared<Budget>(2 * (960 + sizeof(Frame)));
    options.policy = Policy::Live;
    auto a = std::make_shared<Endpoint>(options), b = std::make_shared<Endpoint>(options);
    check(a->acquire(small) && b->acquire(small), "aggregate budget attach");
    auto r1 = a->reserve(960), r2 = b->reserve(960);
    check(r1 && r2 && !b->reserve(960), "aggregate high-water");
    check(b->stats().drops == 1, "live budget rejection is accounted");
    r1.reset();
    check(bool(b->reserve(960)), "aggregate credit recovery");
    options.policy = Policy::Integrity;
    auto integrity = std::make_shared<Endpoint>(options);
    check(integrity->acquire(small), "aggregate integrity attach");
    auto held = a->reserve(960);
    check(held && !integrity->reserve(960) && integrity->state() == State::Failed,
          "aggregate recorder failure is explicit");
}

void replacementBudget()
{
    auto client = clientBudget();
    Options options;
    options.format = Format::video(1920, 1080, 30);
    auto track = std::make_shared<Track>(options.format, options.direction);
    std::vector<FramePtr> retained;
    for (unsigned i = 0; i != 10; ++i) {
        auto endpoint = std::make_shared<Endpoint>(options);
        check(track->attach(endpoint, client), "successive track attachment");
        auto frame = endpoint->reserve(options.format.unit);
        check(bool(frame), "lease from active attachment");
        retained.push_back(std::move(frame));
    }
    auto endpoint = std::make_shared<Endpoint>(options);
    check(track->attach(endpoint, client), "attach before the stale leases drain");
    check(!endpoint->reserve(options.format.unit), "track limit spans retired attachments");
    retained.pop_back();
    check(bool(endpoint->reserve(options.format.unit)), "released track credit becomes available");
    track->close();
    retained.clear();
    check(client->used() == 0, "retired attachments fully accounted");
}

void buffering()
{
    Options options;
    options.capacity = 20;
    options.target = 3;
    auto budget = clientBudget();
    auto source = std::make_shared<Endpoint>(options);
    check(source->acquire(budget), "source active");
    auto now = Clock::now();
    check(source->beginCallback(now), "one callback admitted");
    check(!source->beginCallback(now), "deduplicated");
    source->finishCallback(false, now + 140ms);
    const auto expanded = source->stats().target;
    check(expanded > 3 && expanded <= 20, "adaptive increases within budget");
    for (unsigned i = 0; i != 64; ++i) {
        now += 1ms;
        check(source->beginCallback(now), "subsequent refill");
        source->finishCallback(false, now);
    }
    check(source->stats().target < expanded && source->stats().target >= 3, "adaptive shrink");
    check(source->beginCallback(now), "schedule wait");
    source->finishCallback(true, now);
    check(!source->deliverable(now + 1ms) && source->deliverable(now + 21ms), "retry backoff");
    options.fixed = true;
    auto fixed = std::make_shared<Endpoint>(options);
    check(fixed->acquire(budget) && fixed->beginCallback(now), "fixed starts");
    fixed->finishCallback(false, now + 200ms);
    check(fixed->stats().target == 3, "fixed does not adapt");
}

#ifdef TDLUA_TESTING
void attachmentContention()
{
    Options options;
    options.direction = Direction::Sink;
    options.policy = Policy::Integrity;
    auto session = std::make_shared<Session>(clientBudget(), [] {});
    auto track = session->add(Format::audio(), Direction::Sink);
    auto ep = std::make_shared<Endpoint>(options);
    check(track->tryEndpoint().status == Track::Access::Status::Absent, "attachment absence");
    check(track->attach(ep, session->budget()), "attach integrity sink");
    check(TrackTestProbe::contention(*track).status == Track::Access::Status::Contended,
          "RT access reports contention");
    check(session->start(), "start session worker");
    const auto deadline = Clock::now() + 500ms;
    while (ep->state() == State::Active && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
    check(ep->error() == "attachment_contention" && ep->stats().drops == 1 &&
          track->attachmentContention() == 1, "integrity recorder exposes attachment loss");
    session->stop();
    while (!session->drained() && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
    check(session->drained(), "contended worker drains");
}
#endif

void engineWorker()
{
    auto budget = clientBudget();
    auto session = std::make_shared<Session>(budget, [] {});
    auto tx = session->add(Format::audio(), Direction::Source);
    auto rx = session->add(Format::audio(), Direction::Sink);
    Options options;
    auto producer = std::make_shared<Endpoint>(options);
    options.direction = Direction::Sink;
    auto consumer = std::make_shared<Endpoint>(options);
    check(tx->attach(producer, budget) && rx->attach(consumer, budget), "native tracks");
    feed(*producer, 3);
    check(session->start(), "start I/O worker");
    std::this_thread::sleep_for(20ms);
    check(producer->stats().queued == 1 && consumer->stats().queued == 0,
          "engine mode leaves transport to the caller");
    session->stop();
    auto end = Clock::now() + 1s;
    while (!session->drained() && Clock::now() < end) std::this_thread::sleep_for(1ms);
    check(session->drained() && budget->used() == 0, "native worker drain");
}
}

int main()
{
    try {
        accounting();
        replacementBudget();
        buffering();
        engineWorker();
#ifdef TDLUA_TESTING
        attachmentContention();
#endif
        std::cout << "PASS overflow, aggregate budget, retained frames, buffering and engine mode\n";
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
