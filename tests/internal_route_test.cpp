// Copyright (c) 2018-2026 Giuseppe Marino
// SPDX-License-Identifier: BSD-3-Clause
#include "tdlua/common/receiver.h"

#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>

namespace in = tdlua::internal;
namespace rx = tdlua::receiver;
using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;
using Message = rx::Envelope<int>;

static void check(bool passed, const char *description)
{
    if (!passed) throw std::runtime_error(description);
}

class TestSource final : public rx::Source<int> {
public:
    bool receive(Ms timeout, Message &message) override
    {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait_for(lock, timeout, [&] { return failed_ || !input_.empty(); });
        if (failed_) throw std::runtime_error("controlled receiver failure");
        if (input_.empty()) return false;
        message = std::move(input_.front());
        input_.pop_front();
        return true;
    }

    bool projectUpdate(const Message &message, const in::Route &route,
                       in::Update &update) const override
    {
        update.kind = message.event_type == "option" ? in::UpdateKind::Option : in::UpdateKind::Call;
        if (!route.wants(update.kind)) return false;
        update.name = message.event_type;
        update.local_id = message.value;
        return true;
    }

    in::Reply projectReply(const Message &message, std::size_t) const override
    {
        in::Reply reply;
        reply.kind = in::ReplyKind::Integer;
        reply.number = message.value;
        return reply;
    }

    void push(int client, std::uint64_t id, int value, const char *type = "")
    {
        Message message{};
        message.client = client;
        message.request_id = id;
        message.value = value;
        message.event_type = type;
        std::lock_guard<std::mutex> lock(mutex_);
        input_.push_back(std::move(message));
        changed_.notify_one();
    }

    void fail()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        failed_ = true;
        changed_.notify_one();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Message> input_;
    bool failed_ = false;
};

struct Fixture {
    std::shared_ptr<TestSource> source = std::make_shared<TestSource>();
    rx::Runtime<int> runtime{source, Ms(5)};
    rx::FailureCleanup ledger;
    std::uint64_t owner = runtime.attachOwner(), second_owner = runtime.attachOwner();

    std::shared_ptr<rx::Mailbox<int>> create(int id, std::uint64_t vm)
    {
        ledger.registerClient(id);
        return runtime.createClient(vm, [=] { return id; }).second;
    }

    std::shared_ptr<in::Waiter> send(
        int client, const std::shared_ptr<in::Route> &route, const in::Route::Resource &resource,
        in::Lane lane, in::Charge charge, std::uint64_t &id, int fault = 0)
    {
        return runtime.sendInternal(ledger, client, route, resource, lane, charge, {},
            [&](std::uint64_t incoming) {
                id = incoming;
                if (fault == 1) throw std::runtime_error("pre-send");
                return [fault] { if (fault == 2) throw std::runtime_error("ambiguous send"); };
            });
    }
};

template <class Pred> static void eventually(Pred ready, const char *description)
{
    const auto end = Clock::now() + Ms(1800);
    while (!ready()) {
        check(Clock::now() < end, description);
        std::this_thread::sleep_for(Ms(1));
    }
}

static void correlation()
{
    Fixture f;
    auto a = f.create(1, f.owner), b = f.create(2, f.second_owner);
    in::Route::Options options;
    options.lanes[1] = {1, 150};
    auto ra = f.runtime.attachInternal(1, f.owner, options);
    auto rb = f.runtime.attachInternal(2, f.second_owner, options);
    check(ra && rb && !f.runtime.attachInternal(2, f.owner, options), "isolate owner and client");
    auto ar = ra->resource(), br = rb->resource();
    std::uint64_t first = 0, second = 0, another = 0;
    check(!f.send(1, ra, br, in::Lane::Control, {1, 1}, first), "wrong resource");
    auto rejected = f.send(1, ra, ar, in::Lane::Crypto, {20, 100}, first, 1);
    check(rejected && rejected->outcome() == in::Outcome::Rejected &&
          ra->status().in_flight.requests == 0, "pre-send rejection releases credit");
    auto late = f.send(1, ra, ar, in::Lane::Crypto, {20, 100}, first);
    auto other = f.send(2, rb, br, in::Lane::Crypto, {20, 100}, second);
    check(late && other && in::isInternalId(first) && first != second, "distinct high IDs");
    check(late->waitUntil(Clock::now() + Ms(5)) == in::Outcome::Timeout, "bounded waiter");
    check(ra->status().in_flight.bytes == 120 &&
          !f.send(1, ra, ar, in::Lane::Crypto, {0, 0}, another), "timeout retains credit");
    check(!f.send(1, ra, ar, in::Lane::Control, {0, 1024 * 1024}, another), "byte limit");
    auto independent = f.send(1, ra, ar, in::Lane::Control, {5, 5}, another);
    check(bool(independent), "separate control lane");
    f.source->push(1, second, -1); // real ID belonging to the other client
    f.source->push(2, first, -2);
    f.source->push(99, first, -3);
    f.source->push(2, second, 22);
    f.source->push(1, another, 33);
    check(other->waitUntil(Clock::now() + Ms(1800)) == in::Outcome::Completed &&
          other->reply().number == 22, "wrong-client response did not settle request");
    check(independent->waitUntil(Clock::now() + Ms(1800)) == in::Outcome::Completed &&
          independent->reply().number == 33, "out-of-order response");
    check(ra->status().in_flight.requests == 1, "wrong-client response did not release credit");

    // An ordinary equal ID on both clients remains a public response.
    f.source->push(1, 7, 111);
    f.source->push(2, 7, 222);
    Message item;
    check(a->popUntil(Clock::now() + Ms(1800), item) == rx::Pop::Item &&
          item.request_id == 7 && item.value == 111, "first raw reply");
    check(b->popUntil(Clock::now() + Ms(1800), item) == rx::Pop::Item &&
          item.request_id == 7 && item.value == 222, "second raw reply");
    f.source->push(1, first, 44);
    f.source->push(1, first, 55);
    eventually([&] { return ra->status().in_flight.requests == 0; }, "late releases credit");
    check(late->outcome() == in::Outcome::Timeout, "late reply cannot revive waiter");
    check(a->popUntil(Clock::now() + Ms(20), item) == rx::Pop::Timeout, "duplicate stays private");

    auto ambiguous = f.send(1, ra, ar, in::Lane::Crypto, {5, 5}, first, 2);
    check(ambiguous && ambiguous->outcome() == in::Outcome::Ambiguous &&
          ra->status().in_flight.requests == 1, "ambiguous send retains credit");
    std::uint64_t stale_id = 0;
    auto stale = f.send(1, ra, ar, in::Lane::Control, {5, 5}, stale_id);
    check(bool(stale), "prepare old generation");
    ra->revoke(ar);
    check(stale->outcome() == in::Outcome::Revoked, "resource revoke wakes old waiter");
    f.source->push(1, stale_id, 77);
    auto new_generation = ra->resource();
    check(!f.send(1, ra, ar, in::Lane::Control, {5, 5}, another), "obsolete generation cannot send");
    auto pending = f.send(1, ra, new_generation, in::Lane::Control, {5, 5}, another);
    check(bool(pending), "new generation can send");
    check(stale->outcome() == in::Outcome::Revoked, "reply to old generation stays revoked");
    f.runtime.detachOwner(f.owner);
    check(pending->outcome() == in::Outcome::Revoked && !ra->status().drained,
          "detach revokes waiter but retains transport");
    f.source->push(1, first, 66);
    f.source->push(1, another, 77);
    eventually([&] { return ra->status().drained; }, "detach drains only after both responses");
    check(rb->status().state == in::LocalState::Open, "another owner remains usable");
    f.runtime.cleanupTerminal(1);
    f.runtime.cleanupTerminal(2);
    f.runtime.detachOwner(f.second_owner);
    std::cout << "PASS correlation, timeout, late and duplicate delivery, ambiguous and detach\n";
}

static void saturation()
{
    Fixture f;
    f.create(1, f.owner);
    f.create(2, f.second_owner);
    in::Route::Options options;
    options.lanes[0] = {256, 8 * 1024 * 1024};
    options.update_capacity = 1;
    options.interests = in::Route::interest(in::UpdateKind::Option) |
        in::Route::interest(in::UpdateKind::Call);
    auto terminal = std::make_shared<std::promise<in::LocalState>>();
    auto native_close = terminal->get_future();
    options.on_close = [terminal](in::LocalState state) { terminal->set_value(state); };
    auto ra = f.runtime.attachInternal(1, f.owner, options);
    options.on_close = {};
    auto rb = f.runtime.attachInternal(2, f.second_owner, options);
    check(ra && rb, "attach routes");
    const auto ar = ra->resource(), br = rb->resource();
    std::uint64_t first = 0, second = 0;
    auto first_result = f.send(1, ra, ar, in::Lane::Control, {0, 7 * 1024 * 1024}, first);
    check(bool(first_result), "first client reserves runtime byte credits");
    check(!f.send(2, rb, br, in::Lane::Control, {0, 2 * 1024 * 1024}, second),
          "runtime aggregate bound");
    auto hold = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto wait = release->get_future().share();
    auto entered = hold->get_future();
    check(ra->post(ar, [hold, wait] {
        hold->set_value();
        wait.wait_for(Ms(2500));
    }), "control command admitted");
    check(entered.wait_for(Ms(1800)) == std::future_status::ready, "command entered");
    f.source->push(1, 0, 1, "option");
    f.source->push(1, 0, 2, "option");
    eventually([&] { return ra->status().coalesced == 1; }, "replaceable update coalesces");
    f.source->push(1, 0, 1, "call");
    check(first_result->waitUntil(Clock::now() + Ms(1800)) == in::Outcome::Revoked &&
          ra->status().state == in::LocalState::Overflow, "critical edge overflow revokes route");
    check(!ra->status().drained && ra->status().high_water == 1, "bounded queue and active worker");
    f.source->push(1, first, 1);
    eventually([&] { return ra->status().in_flight.requests == 0; }, "release in-flight after revoke");
    auto second_result = f.send(2, rb, br, in::Lane::Control, {0, 2 * 1024 * 1024}, second);
    check(bool(second_result), "aggregate credit recovered");
    f.source->fail();
    check(second_result->waitUntil(Clock::now() + Ms(1800)) == in::Outcome::Revoked &&
          rb->status().state == in::LocalState::Failed &&
          !rb->status().drained, "failure wakes independent of executor and retains credit");
    f.runtime.cleanupTerminal(2); // verified transport retirement in the test
    eventually([&] { return rb->status().drained; }, "terminal clears quarantined credit");
    release->set_value();
    check(native_close.wait_for(Ms(1800)) == std::future_status::ready &&
          native_close.get() == in::LocalState::Overflow, "native terminal delivered once");
    eventually([&] { return ra->status().drained; }, "close waits for running callback to exit");
    f.runtime.detachOwner(f.second_owner);
    f.runtime.detachOwner(f.owner);
    std::cout << "PASS saturation, coalescing, pending credits, failure and actual drain\n";
}

static void ambiguousContinuation()
{
    Fixture f;
    f.create(1, f.owner);
    in::Route::Options options;
    options.lanes[0] = {1, 150};
    auto route = f.runtime.attachInternal(1, f.owner, options);
    check(bool(route), "attach route for ambiguity");
    const auto resource = route->resource();
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto started = entered->get_future();
    auto resume = release->get_future().share();
    check(route->post(resource, [entered, resume] {
        entered->set_value();
        resume.wait_for(Ms(2200));
    }), "park executor");
    check(started.wait_for(Ms(1500)) == std::future_status::ready, "executor parked");

    auto notice = std::make_shared<std::promise<in::Outcome>>();
    auto delivered = notice->get_future();
    std::uint64_t id = 0, unused = 0;
    auto waiter = f.runtime.sendInternal(f.ledger, 1, route, resource, in::Lane::Control,
        {20, 100}, [notice](const in::Waiter &result) { notice->set_value(result.outcome()); },
        [&](std::uint64_t assigned) {
            id = assigned;
            return [] { throw std::runtime_error("ambiguous send"); };
        });
    check(waiter && waiter->outcome() == in::Outcome::Ambiguous, "ambiguous waiter wakes");
    check(route->status().in_flight.requests == 1, "transport still pending");
    f.source->push(1, id, 42);
    eventually([&] { return route->status().in_flight.requests == 0; }, "transport retired");
    check(!f.send(1, route, resource, in::Lane::Control, {20, 100}, unused),
          "queued continuation still occupies reserved slot");
    release->set_value();
    check(delivered.wait_for(Ms(1600)) == std::future_status::ready &&
          delivered.get() == in::Outcome::Ambiguous, "original local outcome delivered once");
    std::shared_ptr<in::Waiter> rejected;
    eventually([&] {
        rejected = f.send(1, route, resource, in::Lane::Control, {20, 100}, unused, 1);
        return bool(rejected);
    }, "completion and continuation returned the slot");
    check(rejected->outcome() == in::Outcome::Rejected, "reused budget after cancellation");
    f.runtime.cleanupTerminal(1);
    f.runtime.detachOwner(f.second_owner);
    f.runtime.detachOwner(f.owner);
    std::cout << "PASS ambiguous continuation shares its charge with transport\n";
}

int main()
{
    try {
        correlation();
        saturation();
        ambiguousContinuation();
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
