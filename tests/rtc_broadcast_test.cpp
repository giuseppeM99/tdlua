// SPDX-License-Identifier: BSD-3-Clause
#include "tdlua/media/rtc_broadcast.h"

#include <future>
#include <iostream>

using namespace std::chrono_literals;
namespace in = tdlua::internal;
namespace media = tdlua::media;

namespace {
void require(bool condition, const char *reason)
{
    if (!condition) throw std::runtime_error(reason);
}

void await(const auto &condition)
{
    const auto deadline = in::Waiter::Clock::now() + 4s;
    while (!condition()) {
        require(in::Waiter::Clock::now() < deadline, "Broadcast test deadline");
        std::this_thread::sleep_for(2ms);
    }
}

struct Transport {
    std::mutex mutex;
    std::vector<std::uint64_t> requests;
    std::uint64_t id = 0;
    std::atomic<unsigned> ready{0}, not_ready{0}, fatal{0};

    auto send(const std::shared_ptr<in::Route> &route, const in::Route::Resource &scope,
              const media::RtcRequest &request, std::size_t limit, in::Route::Continuation done)
    {
        std::lock_guard lock(mutex);
        auto waiter = route->admit(++id, scope, in::Lane::Broadcast, request.charge(), limit, std::move(done));
        if (waiter) requests.push_back(id);
        return waiter;
    }

    auto admitted()
    {
        std::lock_guard lock(mutex);
        return requests;
    }
};

struct Fixture {
    std::shared_ptr<in::Route> route;
    const std::shared_ptr<Transport> td = std::make_shared<Transport>();
    std::shared_ptr<media::BroadcastSource> source;

    Fixture()
    {
        in::Route::Options options;
        options.lanes[static_cast<std::size_t>(in::Lane::Broadcast)] = {3, 3 * (media::max_stream_part + 4096)};
        route = std::make_shared<in::Route>(std::make_shared<in::Budget>(), std::move(options), [] {});
        route->start();
        source = std::make_shared<media::BroadcastSource>(route,
            [transport = td](const auto &owner, const auto &scope, const auto &request, auto limit, auto done) {
                return transport->send(owner, scope, request, limit, std::move(done));
            }, 1, [transport = td](bool fatal) { if (fatal) ++transport->fatal; });
    }

    ~Fixture() { route->close(in::LocalState::TransportTerminal, true); }

    auto request(std::int64_t time)
    {
        return source->request(time, [transport = td](auto part) {
            if (part.edge || part.status == media::BroadcastSource::Status::Ready) ++transport->ready;
            else ++transport->not_ready;
        });
    }

    void stop()
    {
        auto done = std::make_shared<std::promise<void>>();
        require(route->post(route->resource(), [source = source, done] { source->stop(); done->set_value(); }),
            "stop command rejected");
        require(done->get_future().wait_for(4s) == std::future_status::ready, "stop command stalled");
    }
};

void cancellationAndBudget()
{
    Fixture f;
    const auto cancelled = f.request(1730000000000LL);
    await([&] { return f.td->admitted().size() == 1; });
    cancelled->store(true);
    f.route->settle(f.td->admitted().front(), in::Outcome::Completed, {in::ReplyKind::Bytes, 0, "ignored"});
    await([&] { return f.source->stats().cancelled == 1; });
    require(f.td->ready == 0 && f.td->not_ready == 0, "cancelled consumer received a completion");
    for (int i = 0; i < 4; ++i) f.request(1730000001000LL + i * 1000);
    await([&] { return f.source->stats().refused == 1; });
    require(f.source->stats().transport.in_flight.requests == 3 && f.td->not_ready == 1,
            "Broadcast request budget did not hold");
    const auto unrelated = f.route->resource();
    auto control = f.route->admit(1000, unrelated, in::Lane::Control, 32, 256, {});
    auto crypto = f.route->admit(1001, unrelated, in::Lane::Crypto, 64, 256, {});
    require(control && crypto, "saturated Broadcast lane blocked separate control or crypto admission");
    f.stop();
    require(!f.source->drained(), "stop released transport credits before completion");
    f.route->settle(1000, in::Outcome::Completed, {in::ReplyKind::Ok});
    f.route->settle(1001, in::Outcome::Completed, {in::ReplyKind::Bytes, 0, "test"});
    require(control->outcome() == in::Outcome::Completed && crypto->outcome() == in::Outcome::Completed,
            "Broadcast cancellation crossed into another request scope");
    const auto admitted = f.td->admitted();
    for (auto it = admitted.begin() + 1; it != admitted.end(); ++it)
        f.route->settle(*it, in::Outcome::Completed, {in::ReplyKind::Bytes, 0, "late"});
    await([&] { return f.source->drained(); });
    require(f.source->stats().transport.late == 3 && f.td->not_ready == 1, "late reply crossed invalidation");
}

void saturatedQueueIsolatesBroadcastFailure()
{
    Fixture f;
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto gate = release->get_future().share();
    auto other = f.route->resource();
    require(f.route->post(other, [entered, gate] { entered->set_value(); gate.wait(); }), "blocker admitted");
    require(entered->get_future().wait_for(4s) == std::future_status::ready, "blocker started");
    for (int i = 0; i < 32; ++i)
        require(f.route->post(other, [] {}), "ordinary queue filled");
    f.request(1730000000000LL);
    require(f.route->status().state == in::LocalState::Open, "Broadcast fault closed unrelated scope");
    auto control = f.route->admit(1000, other, in::Lane::Control, 32, 256, {});
    auto crypto = f.route->admit(1001, other, in::Lane::Crypto, 64, 256, {});
    require(control && crypto, "unrelated lanes remain available");
    f.route->settle(1000, in::Outcome::Completed, {in::ReplyKind::Ok});
    f.route->settle(1001, in::Outcome::Completed, {in::ReplyKind::Bytes, 0, "test"});
    release->set_value();
    await([&] { return f.td->fatal == 1; });
    require(f.route->status().state == in::LocalState::Open, "session fault invalidated client route");
    require(control->outcome() == in::Outcome::Completed && crypto->outcome() == in::Outcome::Completed,
            "unrelated request completions lost");
}

void invalidAndFlood()
{
    Fixture invalid;
    for (int i = 0; i < 4; ++i) {
        invalid.request(1730000000000LL + i * 1000);
        await([&] { return invalid.td->admitted().size() == std::size_t(i + 1); });
        invalid.route->settle(invalid.td->admitted().back(), in::Outcome::Completed,
                              {in::ReplyKind::Bytes, 0, "invalid container"});
        await([&] { return invalid.source->stats().invalid == unsigned(i + 1); });
    }
    await([&] { return invalid.td->fatal == 1; });
    require(invalid.td->ready == 0 && invalid.td->not_ready == 3, "invalid payload reached unified decoder");
    Fixture flood;
    flood.request(0);
    await([&] { return flood.td->admitted().size() == 1; });
    flood.route->settle(flood.td->admitted().front(), in::Outcome::Completed,
                       {in::ReplyKind::Error, 429, "FLOOD_WAIT_45"});
    await([&] { return flood.td->fatal == 1; });
    flood.request(0);
    require(flood.td->admitted().size() == 1 && flood.td->not_ready == 0, "flood limit initiated another request");
}
} // namespace

int main()
{
    try {
        cancellationAndBudget();
        saturatedQueueIsolatesBroadcastFailure();
        invalidAndFlood();
        std::cout << "PASS Broadcast budget, cancellation, late completion, invalid wrapper and flood limit\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
