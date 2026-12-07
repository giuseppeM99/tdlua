// Copyright (c) 2018-2026 Giuseppe Marino
// SPDX-License-Identifier: BSD-3-Clause

#ifdef TDLUA_TEST_BACKEND_JSON
#include "tdlua/backend/json/client.h"
#include "tdlua/backend/json/runtime.h"
using Client = TDLua;
using Backend = JsonRuntime;
#else
#include "tdlua/backend/native/client.h"
#include "tdlua/backend/native/runtime.h"
using Client = NativeTDLua;
using Backend = NativeRuntime;
extern "C" void tdlua_native_test_inject(int client, int value, int terminal);
#endif

#include "tdlua/binding/lua_binding.h"

#ifdef TDLUA_MEDIA_ENABLED
#ifdef TDLUA_TEST_BACKEND_JSON
#include "../src/backend/json/rtc.h"
#else
#include <td/telegram/td_api.h>
#include "../src/backend/native/rtc.h"
#endif
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;
using Us = std::chrono::microseconds;

#ifdef TDLUA_TEST_BACKEND_JSON
void inject(int client, int value)
{
    Backend::instance().injectReceivedForTesting(client,
        {{"@type", "updateOption"}, {"name", "tdlua_probe"},
         {"value", {{"@type", "optionValueString"}, {"value", std::to_string(value)}}}});
}
#else
void inject(int client, int value) { tdlua_native_test_inject(client, value, 0); }
#endif

void check(bool value, const char *description)
{
    if (!value) throw std::runtime_error(description);
}

template <class Predicate>
bool until(Predicate ready, Ms timeout = Ms(3000))
{
    const auto end = Clock::now() + timeout;
    while (!ready()) {
        if (Clock::now() >= end) return false;
        std::this_thread::sleep_for(Ms(1));
    }
    return true;
}

class Vm {
public:
    Vm() : lua(luaL_newstate())
    {
        if (!lua) throw std::bad_alloc();
        luaL_openlibs(lua);
        luaopen_tdlua(lua);
        lua_setglobal(lua, "tdlua");
        lua_settop(lua, 0);
        run("tdlua.setLogLevel(0)");
    }
    ~Vm() { if (lua) lua_close(lua); }
    void run(const char *chunk)
    {
        if (luaL_dostring(lua, chunk) != LUA_OK)
            throw std::runtime_error(lua_tostring(lua, -1));
    }
    bool truth(const char *chunk)
    {
        run(chunk);
        const bool value = lua_toboolean(lua, -1) != 0;
        lua_pop(lua, 1);
        return value;
    }
    Client &client(const char *name)
    {
        lua_getglobal(lua, name);
        auto client = static_cast<Client *>(tdlua_binding::get_client(lua));
        lua_pop(lua, 1);
        if (!client) throw std::runtime_error("missing Lua client");
        return *client;
    }
private:
    lua_State *lua;
};

static void publicHandlers()
{
    Vm vm;
    vm.run(R"(
        a, b = tdlua(), tdlua()
        old, fresh, other = 0, 0, 0
        a:on('updateOption', function(u) if u.name == 'tdlua_probe' then old = old + 1 end end)
        a:on('updateOption', function(u)
            if u.name ~= 'tdlua_probe' then return end
            assert(u.value.value == '11')
            fresh = fresh + 1
        end)
        b:on('updateOption', function(u)
            if u.name ~= 'tdlua_probe' then return end
            assert(u.value.value == '22')
            other = other + 1
        end)
    )");
    auto &backend = Backend::instance();
    auto &a = vm.client("a");
    auto &b = vm.client("b");
    const int aid = a.clientIdForTesting(), bid = b.clientIdForTesting();
    // Equal per-client request IDs and interleaved updates share one receiver.
    vm.run(R"(
        assert(not pcall(a.send, a, {_ = 'getOption', name = 'version', ['@extra'] = {mark = 'a'}}))
        ia = a:send({_ = 'getOption', name = 'version'})
        ib = b:send({_ = 'getOption', name = 'version'})
        assert(ia == ib)
    )");
    auto aw = a.readiness(), bw = b.readiness();
    check(aw.enableWatch(false) && bw.enableWatch(false), "watch both clients");
    inject(bid, 22);
    inject(aid, 11);
    vm.run(R"(
        local function collect(c, id)
            for i = 1, 25 do
                local u = c:receive(0.1)
                if u and u._request_id == id then
                    assert(u._ == 'optionValueString' and #u.value > 0)
                    return u
                end
            end
            error('raw response missing')
        end
        ra, rb = collect(a, ia), collect(b, ib)
        for i = 1, 10 do
            if fresh == 1 and other == 1 then break end
            a:receive(0.05)
            b:receive(0.05)
        end
        assert(old == 0 and fresh == 1 and other == 1)
        a:off('updateOption')
        a:off('updateOption')
    )");
    // B keeps the shared receiver alive. A has no subscription or consumer,
    // so the registry can only report a handler type if on/off was unbalanced.
    aw.disableWatch();
    check(!backend.engine().needsHandlerType(aid), "native handler registry is empty after off");
    const auto before = backend.stats().dropped_unsolicited;
    inject(aid, 33);
    check(until([&] { return backend.stats().dropped_unsolicited > before; }),
          "duplicate on/off balances native registration");
    vm.run("a:on('updateOption', function(u) if u.name == 'tdlua_probe' then error('handler diagnostic', 0) end end)");
    inject(aid, 44);
    vm.run(R"(
        for i = 1, 20 do
            local ok, err = pcall(a.receive, a, 0.1)
            if not ok then
                assert(err:find('handler diagnostic', 1, true))
                a:off('updateOption')
                recovered = true
                break
            end
        end
        assert(recovered)
    )");
    vm.run(R"(
        a:close()
        for i = 1, 30 do
            a:receive(0.1)
            if a:isClosed() then break end
        end
        assert(a:isClosed() and not b:isClosed())
        assert(b:getOption({name='version'}):wait(2)._ == 'optionValueString')
    )");
    std::cout << "PASS handler replacement, off, retention, errors, raw correlation and independent close\n";
}

#ifndef TDLUA_I1_BASELINE
namespace in = tdlua::internal;

#ifndef TDLUA_TEST_BACKEND_JSON
extern "C" void tdlua_native_test_inject_call(int client, int local_id);
#endif
static void injectCall(int client, int local_id)
{
#ifdef TDLUA_TEST_BACKEND_JSON
    Backend::instance().injectReceivedForTesting(client,
        {{"@type", "updateCall"}, {"call", {{"id", local_id}}}});
#else
    tdlua_native_test_inject_call(client, local_id);
#endif
}

static void integratedRoute()
{
    Backend &backend = Backend::instance();
    in::Route::Options options;
    options.interests = in::Route::interest(in::UpdateKind::Option) |
        in::Route::interest(in::UpdateKind::Call);
    struct Probe {
        std::atomic<int> observed{0}, second{0}, call_a{0}, call_b{0};
        std::promise<void> blocked;
        std::atomic<long long> parse_us{0}, route_us{0}, queue_us{0};
    };
    auto probe = std::make_shared<Probe>();
    std::promise<void> released;
    auto unblock = released.get_future().share();
    auto entered = probe->blocked.get_future();
    options.accepts_update = [](const in::Update &update) {
        return update.kind != in::UpdateKind::Call || update.local_id != 88;
    };
    options.observe = [probe, unblock](const in::Update &update) {
        if (update.kind == in::UpdateKind::Call) probe->call_a = int(update.local_id);
        if (update.name != "tdlua_probe") return;
        probe->parse_us = std::chrono::duration_cast<Us>(update.received - update.backend_received).count();
        probe->route_us = std::chrono::duration_cast<Us>(update.queued - update.received).count();
        probe->queue_us = std::chrono::duration_cast<Us>(update.dispatched - update.queued).count();
        if (++probe->observed == 1) {
            probe->blocked.set_value();
            unblock.wait_for(Ms(5500));
        }
    };
    Vm vm;
    vm.run("a,b=tdlua(),tdlua()");
    auto av = vm.client("a").readiness();
    auto bv = vm.client("b").readiness();
    const int a = vm.client("a").clientIdForTesting();
    const int b = vm.client("b").clientIdForTesting();
    check(av.enableWatch(false), "existing wake descriptor");
    auto ra = backend.engine().attachInternal(a, av.owner(), options);
    options.observe = [probe](const in::Update &u) {
        if (u.kind == in::UpdateKind::Call) probe->call_b = int(u.local_id);
        if (u.name == "tdlua_probe") ++probe->second;
    };
    auto rb = backend.engine().attachInternal(b, bv.owner(), options);
    check(ra && rb && !av.hasWork(), "lazy route does not create owner work");
    check(av.wakeFd() >= 0, "wake FD");
    auto scope = ra->resource(), other = rb->resource();
    inject(a, 1);
    check(entered.wait_for(Ms(3000)) == std::future_status::ready, "route receives before retention");
    injectCall(a, 77);
    injectCall(b, 77);
    inject(b, 2);
    check(until([&] { return probe->second.load() == 1 && probe->call_b.load() == 77; }),
          "second client and synthetic call progress");
    check(probe->call_a == 0, "another client never enters blocked client's lane");
    const auto sent = Clock::now();
    auto reply = backend.sendInternal(a, ra, scope, in::Lane::Crypto, {"version"}, 1024);
    check(reply && reply->waitUntil(sent + Ms(1800)) == in::Outcome::Completed &&
          reply->reply().kind == in::ReplyKind::Text && !reply->reply().text.empty(),
          "backend request and completion while executor blocked");
    const auto settled = reply->completedAt();
    const auto completed_us = std::chrono::duration_cast<Us>(settled - sent).count();
    const auto waited_us = std::chrono::duration_cast<Us>(Clock::now() - settled).count();
    auto completion = std::make_shared<std::promise<void>>();
    auto future = completion->get_future();
    const auto second_sent = Clock::now();
    auto continuation = backend.sendInternal(b, rb, other, in::Lane::Control,
        {"version"}, 1024, [completion](const in::Waiter &w) {
            if (w.reply().kind == in::ReplyKind::Text) completion->set_value();
        });
    check(continuation && future.wait_for(Ms(1800)) == std::future_status::ready,
          "second executor continuation");
    const auto continued_us = std::chrono::duration_cast<Us>(Clock::now() - second_sent).count();
    std::this_thread::sleep_until(sent + Ms(2100)); // Lua pump remains suspended
    released.set_value();
    check(until([&] { return probe->call_a.load() == 77; }),
          "same local call ID was preserved in both independent client lanes");
    check(!av.hasWork(), "private replies and unregistered update remain off the mailbox");
    vm.run(R"(
        received = 0
        a:on('updateOption', function(u)
            if u.name == 'tdlua_probe' then received = received + 1 end
        end)
    )");
    inject(a, 3);
    check(until([&] { return probe->observed.load() == 2; }), "update reached native observer");
    vm.run(R"(
        for i = 1, 10 do a:receive(0.05) end
        assert(received == 1)
    )");

    vm.run("filtered_public=0; a:on('updateCall', function(u) if u.call.id==88 then filtered_public=filtered_public+1 end end)");
    injectCall(a, 88);
    vm.run(R"(
        for i = 1, 20 do
            a:receive(0.05)
            if filtered_public == 1 then break end
        end
        assert(filtered_public == 1, 'internally filtered update must remain public')
    )");
    check(probe->call_a == 77, "filtered update must not enter the native observer");

    av.clearWake();
    const auto one = ra->subscribe(), two = ra->subscribe();
    check(av.hasWork() && av.wait(500) == 1, "snapshot rings existing descriptor");
    av.clearWake();
    in::LocalState snapshot = in::LocalState::Failed;
    check(!ra->take(one, snapshot) && ra->take(two, snapshot) &&
          snapshot == in::LocalState::Open, "one snapshot for current registration");
    check(!av.hasWork() && av.wait(30) == 0, "snapshot drain returns idle");
    ra->close(in::LocalState::Revoked);
    check(av.wait(500) == 1 && av.hasWork(), "terminal rings new work");
    check(ra->take(two, snapshot) && snapshot == in::LocalState::Revoked,
          "requested terminal delivered");
    ra->close(in::LocalState::Revoked);
    check(!ra->take(two, snapshot), "idempotent close");
    const auto replay = ra->subscribe();
    check(ra->take(replay, snapshot) && !ra->take(replay, snapshot),
          "terminal replay once per registration");
    av.clearWake();
    check(!av.hasWork() && av.wait(30) == 0, "consultable terminal is idle");
    check(until([&] { return ra->status().drained; }), "local route drained");
    check(rb->status().state == in::LocalState::Open, "another client unaffected");
    // Use the ordinary Lua receive/pump with the owner-only subscription.
    auto &client = vm.client("a");
    const auto owner_thread = std::this_thread::get_id();
    int callbacks = 0;
    check(!client.setInternalStateObserver(rb, [](in::LocalState) {}),
          "separate client cannot register owner callback");
    check(client.setInternalStateObserver(ra, [&](in::LocalState state) {
        check(state == in::LocalState::Revoked && std::this_thread::get_id() == owner_thread,
              "owner callback state and affinity");
        ++callbacks;
    }), "register snapshot for owner pump");
    check(callbacks == 0 && av.hasWork(), "registration publishes deferred owner work");
    vm.run("a:receive(1)");
    check(callbacks == 1 && !av.hasWork(), "normal receive consumes requested owner work");
    check(client.setInternalStateObserver({}, {}), "unregister owner callback");
    auto &other_client = vm.client("b");
    std::vector<in::LocalState> other_notices;
    check(other_client.setInternalStateObserver(rb, [&](in::LocalState state) {
        other_notices.push_back(state);
    }), "register second owner notice");
    vm.run("b:receive(0)");
    check(other_notices == std::vector<in::LocalState>{in::LocalState::Open},
          "second owner snapshot");
    av.clearWake();
    auto closing = std::async(std::launch::async, [rb] {
        std::this_thread::sleep_for(Ms(50));
        rb->close(in::LocalState::Revoked);
    });
    const auto parked = Clock::now();
    vm.run("b:receive(1)");
    const auto wake_delay = std::chrono::duration_cast<Ms>(Clock::now() - parked);
    closing.get();
    check(other_notices.size() == 2 && other_notices.back() == in::LocalState::Revoked &&
          wake_delay < Ms(900), "publication wakes a blocking existing receive");
    check(other_client.setInternalStateObserver({}, {}), "clear second observer");
    vm.run("a:close(); b:close()");
    check(until([&] { return ra->status().transport_terminal && rb->status().transport_terminal; }),
          "real TDLib close and terminal transport");
    std::cout << "PASS integrated route and owner wake, native progress with 2100 ms idle owner"
              << ",update_enqueue_to_executor_us=" << probe->queue_us
              << ",receive_to_acquired_us=" << probe->parse_us
              << ",acquired_to_enqueue_us=" << probe->route_us
              << ",send_to_completion_us=" << completed_us
              << ",completion_to_waiter_us=" << waited_us
              << ",send_to_continuation_us=" << continued_us
              << ",blocked_owner_wake_ms=" << wake_delay.count() << '\n';
}
#endif

#ifdef TDLUA_MEDIA_ENABLED
#ifndef TDLUA_TEST_BACKEND_JSON
extern "C" void tdlua_native_test_inject_rtc_call(int client, int call, int terminal);
#endif
static void injectPendingCall(int client, int call, bool terminal = false)
{
#ifdef TDLUA_TEST_BACKEND_JSON
    Backend::instance().injectReceivedForTesting(client, {{"@type", "updateCall"},
        {"call", {{"@type", "call"}, {"id", call}, {"user_id", 789}, {"is_outgoing", false},
                 {"is_video", false}, {"state", {{"@type", terminal ? "callStateError" : "callStatePending"}}}}}});
#else
    tdlua_native_test_inject_rtc_call(client, call, terminal);
#endif
}

static void rtcClientClose()
{
    const char *modes[] = {
        "local r=c:close(); if type(r)=='userdata' then r=r:wait(3) end; assert(r and r._=='ok')",
        "local r=c:execute{_='close'}:wait(3); assert(r and r._=='ok')",
        "c=nil; collectgarbage('collect'); collectgarbage('collect')",
    };
    for (unsigned mode = 0; mode < 3; ++mode) {
        Vm vm;
        vm.run(R"(
            c=tdlua()
            calls=assert(c:media())
            public_pending=false
            c:on('updateCall',function() public_pending=true end)
        )");
        injectPendingCall(vm.client("c").clientIdForTesting(), 91);
        vm.run(R"(
            for i=1,20 do
                if public_pending then break end
                c:receive(0.05)
            end
            assert(public_pending)
            s=calls:attach('private',91)
            for i=1,20 do
                if s:state().signaling_confirmed then break end
                c:receive(0.05)
            end
            assert(s:state().signaling_confirmed)
        )");
        vm.run(modes[mode]);
        if (mode < 2) vm.run(R"(
            for i=1,40 do
                if c:isClosed() then break end
                c:receive(0.05)
            end
            assert(c:isClosed())
        )");
        check(until([&] { return vm.truth("return s:drained()"); }),
              "client shutdown drains native RTC session");
        if (mode == 0) {
            // The real offline TDLib client rejects discardCall. Its correlated
            // error proves the request reached TDLib before close changed state.
            vm.run("assert(s:state().close_reply=='error' and s:state().remote_cleanup=='uncertain')");
        } else {
            vm.run("assert(s:state().close_reply=='none' and s:state().remote_cleanup=='uncertain')");
        }
    }
    {
        Vm vm;
        vm.run("c=tdlua()");
        const auto owner = std::this_thread::get_id();
        auto thread = std::make_shared<std::promise<std::thread::id>>();
        auto ran = thread->get_future();
        auto &engine = Backend::instance().engine();
        check(engine.scheduleDisposal(vm.client("c").clientIdForTesting(),
              [thread] { thread->set_value(std::this_thread::get_id()); }), "native disposal admitted");
        check(ran.wait_for(Ms(750)) == std::future_status::ready && ran.get() != owner,
              "finalizer handoff runs on the receiver even without ordinary demand");
    }
    std::cout << "PASS ordered, forced and GC client close with a managed RTC session\n";
}

static void projectedRtcUpdates()
{
    Vm vm;
    vm.run(R"(
        c = tdlua()
        calls = assert(c:media())
        updates = 0
        c:on("updateCall", function(u) if u.call.id == 90 then updates = updates + 1 end end)
    )");
    const int id = vm.client("c").clientIdForTesting();
    injectPendingCall(id, 90);
    vm.run(R"(
        for i=1,20 do
            if updates==1 then break end
            c:receive(0.05)
        end
        assert(updates==1)
        assert(calls:session("private",90)==nil, "unsolicited update cannot adopt call")
        s=calls:attach("private",90)
        f=s:ready()
        for i=1,20 do
            if s:state().signaling_confirmed then break end
            c:receive(0.05)
        end
        assert(s:state().lifecycle=="pending" and s:state().signaling_confirmed)
        assert(not f:ready())
    )");
    injectPendingCall(id, 90, true);
    // The test pokes no Lua function while the controller consumes the terminal.
    std::this_thread::sleep_for(std::chrono::milliseconds(2050));
    vm.run(R"(
        assert(s:state().lifecycle=="closed" and s:drained())
        assert(updates==1)
        for i=1,20 do
            if updates==2 and f:ready() then break end
            c:receive(0.05)
        end
        assert(updates==2 and f:ready())
    )");
    std::cout << "PASS typed RTC projection before raw retention, explicit attach and owner paused\n";
}
#endif

int main()
{
    try {
#ifdef TDLUA_MEDIA_ENABLED
#ifdef TDLUA_TEST_BACKEND_JSON
        nlohmann::json participant = {{"participant_id", {{"@type", "messageSenderUser"}, {"user_id", 42}}},
            {"order", "1"}, {"audio_source_id", 123}, {"is_muted_for_all_users", true}};
        auto projected = tdlua::media::json_rtc::participant(participant);
        check(projected.present && projected.muted && projected.audio == 123 && projected.owner.id == 42,
              "JSON projects muted listener with nonzero SSRC");
        participant["is_muted_for_all_users"] = false;
        participant["is_muted_for_current_user"] = true;
        check(tdlua::media::json_rtc::participant(participant).muted, "JSON local mute projection");
        participant["is_muted_for_current_user"] = false;
        check(!tdlua::media::json_rtc::participant(participant).muted, "JSON unmute projection");
#else
        namespace api = td::td_api;
        api::groupCallParticipant participant;
        participant.participant_id_ = api::make_object<api::messageSenderUser>(42);
        participant.order_ = "1";
        participant.audio_source_id_ = 123;
        participant.is_muted_for_all_users_ = true;
        participant.is_muted_for_current_user_ = false;
        auto projected = tdlua::media::native_rtc::participant(participant);
        check(projected.present && projected.muted && projected.audio == 123 && projected.owner.id == 42,
              "native projects muted listener with nonzero SSRC");
        participant.is_muted_for_all_users_ = false;
        participant.is_muted_for_current_user_ = true;
        check(tdlua::media::native_rtc::participant(participant).muted, "native local mute projection");
        participant.is_muted_for_current_user_ = false;
        check(!tdlua::media::native_rtc::participant(participant).muted, "native unmute projection");
#endif
#endif
        publicHandlers();
#ifndef TDLUA_I1_BASELINE
        integratedRoute();
#ifdef TDLUA_MEDIA_ENABLED
        projectedRtcUpdates();
        rtcClientClose();
#endif
#endif
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
