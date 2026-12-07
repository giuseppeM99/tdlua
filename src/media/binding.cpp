// SPDX-License-Identifier: BSD-3-Clause
#include "tdlua/media/binding.h"
#include "tdlua/media/runtime.h"
#include "tdlua/binding/lua_binding_common.h"
#include "tdlua/common/internal_route.h"
#include "tdlua/common/request_router.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <thread>
#include <utility>

namespace tdlua::media {
#ifdef TDLUA_TESTING
bool rtcControlledSmoke();
bool broadcastFixtureSmoke(const std::string &fixture);
#endif

namespace {
constexpr char ContextName[] = "tdlua.media.context";
constexpr char SessionName[] = "tdlua.media.session";
constexpr char TrackName[] = "tdlua.media.track";
constexpr char EndpointName[] = "tdlua.media.endpoint";

template<class T>
std::shared_ptr<T> &handle(lua_State *L, int index, const char *name)
{
    auto *object = static_cast<std::shared_ptr<T> *>(luaL_testudata(L, index, name));
    if (!object || !*object) throw std::invalid_argument("media: invalid handle");
    return *object;
}

template<class T>
void push(lua_State *L, const std::shared_ptr<T> &value, const char *name)
{
    auto *storage = lua_newuserdata(L, sizeof(std::shared_ptr<T>));
    new (storage) std::shared_ptr<T>(value);
    luaL_setmetatable(L, name);
}

template<class T>
int destroy(lua_State *L)
{
    using Ptr = std::shared_ptr<T>;
    static_cast<Ptr *>(lua_touserdata(L, 1))->~Ptr();
    return 0;
}

void integer(lua_State *L, const char *name, lua_Integer value)
{
    lua_pushinteger(L, value);
    lua_setfield(L, -2, name);
}

void text(lua_State *L, const char *name, const char *value)
{
    lua_pushstring(L, value);
    lua_setfield(L, -2, name);
}

void boolean(lua_State *L, const char *name, bool value)
{
    lua_pushboolean(L, value);
    lua_setfield(L, -2, name);
}

std::string stringField(lua_State *L, int table, const char *key)
{
    lua_getfield(L, table, key);
    std::string value;
    if (!lua_isnil(L, -1)) {
        if (lua_type(L, -1) != LUA_TSTRING)
            throw std::invalid_argument(std::string("media: expected string for ") + key);
        std::size_t length = 0;
        const auto *text = lua_tolstring(L, -1, &length);
        if (!length || std::memchr(text, 0, length))
            throw std::invalid_argument(std::string("media: invalid string for ") + key);
        value.assign(text, length);
    }
    lua_pop(L, 1);
    return value;
}

bool flag(lua_State *L, int table, const char *key)
{
    lua_getfield(L, table, key);
    if (!lua_isnil(L, -1) && !lua_isboolean(L, -1))
        throw std::invalid_argument(std::string("media: expected boolean for ") + key);
    const bool value = lua_toboolean(L, -1);
    lua_pop(L, 1);
    return value;
}

unsigned count(lua_State *L, int table, const char *key, unsigned fallback = 0)
{
    lua_getfield(L, table, key);
    lua_Integer result = fallback;
    if (!lua_isnil(L, -1) && (!tdlua_lua_integer_value(L, -1, result) ||
        result < 0 || static_cast<unsigned long long>(result) > UINT32_MAX))
        throw std::invalid_argument(std::string("media: invalid integer for ") + key);
    lua_pop(L, 1);
    return static_cast<unsigned>(result);
}

Format format(lua_State *L, int table, Kind kind)
{
    if (lua_isnoneornil(L, table)) {
        if (kind == Kind::Audio) return Format::audio();
        throw std::invalid_argument("media: video format is required");
    }
    if (!lua_istable(L, table)) throw std::invalid_argument("media: expected format table");
    table = lua_absindex(L, table);
    if (kind == Kind::Audio) {
        const auto sample = stringField(L, table, "sample_format");
        const auto order = stringField(L, table, "byte_order");
        if ((!sample.empty() && sample != "s16") || (!order.empty() && order != "little") ||
            count(L, table, "sample_rate", 48000) != 48000 ||
            count(L, table, "channels", 1) != 1)
            throw std::invalid_argument("media: expected PCM S16 little endian mono at 48000 Hz");
        return Format::audio();
    }
    const auto pixel = stringField(L, table, "pixel_format");
    if (!pixel.empty() && pixel != "i420") throw std::invalid_argument("media: expected packed I420");
    return Format::video(count(L, table, "width"), count(L, table, "height"),
                         count(L, table, "fps", 30));
}

void pushFormat(lua_State *L, const Format &fmt)
{
    lua_createtable(L, 0, 11);
    integer(L, "unit_bytes", fmt.unit);
    if (fmt.kind == Kind::Audio) {
        text(L, "sample_format", "s16");
        text(L, "byte_order", "little");
        integer(L, "sample_rate", 48000);
        integer(L, "channels", 1);
        integer(L, "samples_per_unit", 480);
    } else {
        text(L, "pixel_format", "i420");
        integer(L, "width", fmt.width);
        integer(L, "height", fmt.height);
        integer(L, "fps", fmt.fps);
        lua_createtable(L, 3, 0);
        const auto area = fmt.width * fmt.height;
        for (int i = 0; i != 3; ++i) {
            lua_createtable(L, 0, 2);
            integer(L, "offset", i == 0 ? 0 : area + (i - 1) * area / 4);
            integer(L, "stride", i == 0 ? fmt.width : fmt.width / 2);
            lua_rawseti(L, -2, i + 1);
        }
        lua_setfield(L, -2, "planes");
    }
}

struct NativeClient {
    std::mutex mutex;
    std::vector<std::shared_ptr<Session>> sessions;
    bool closed = false;
    void stop() noexcept
    {
        std::lock_guard lock(mutex);
        if (closed) return;
        closed = true;
        for (const auto &session : sessions) session->stop();
    }
    void add(const std::shared_ptr<Session> &session)
    {
        std::lock_guard lock(mutex);
        if (closed || sessions.size() == 4) throw std::runtime_error("media: client closed or session limit");
        sessions.push_back(session);
    }
    void remove(const std::shared_ptr<Session> &session)
    {
        std::lock_guard lock(mutex);
        std::erase(sessions, session);
    }
};

// Keep callbacks under the client core's Lua anchor. A callback capturing its
// client must not make an otherwise unreachable client a registry root.
struct OwnerRef {
    OwnerRef() = default;
    OwnerRef(const OwnerRef &) = delete;
    OwnerRef &operator=(const OwnerRef &) = delete;
    OwnerRef(OwnerRef &&other) noexcept { swap(other); }
    OwnerRef &operator=(OwnerRef &&other) noexcept {
        reset();
        swap(other);
        return *this;
    }
    ~OwnerRef() { reset(); }
    void reset() noexcept {
        if (lua) {
            if (auto owner = core.lock(); owner && pushCoreReferences(lua, owner.get())) {
                luaL_unref(lua, -1, ref);
                lua_pop(lua, 1);
            }
        }
        lua = nullptr;
        ref = LUA_NOREF;
        core.reset();
    }
    void replace(lua_State *L, int index, const std::shared_ptr<SchedulerCore> &owner) {
        const int next = index ? refValue(L, index, owner) : LUA_NOREF;
        reset();
        if (next != LUA_NOREF) {
            ref = next;
            lua = tdlua_lua_main_thread(L);
            core = owner;
        }
    }
    bool valid() const { return ref >= 0; }
    void pushValue(lua_State *L) const {
        auto owner = core.lock();
        if (!owner || !pushCoreReferences(L, owner.get()))
            throw std::runtime_error("media: scheduler detached");
        lua_rawgeti(L, -1, ref);
        lua_remove(L, -2);
    }
private:
    void swap(OwnerRef &other) noexcept {
        std::swap(lua, other.lua);
        std::swap(ref, other.ref);
        core.swap(other.core);
    }
    static int refValue(lua_State *L, int index, const std::shared_ptr<SchedulerCore> &owner) {
        if (!owner) throw std::runtime_error("media: scheduler detached");
        struct Reference { SchedulerCore *owner; int result; } data{owner.get(), LUA_NOREF};
        protectedLuaValues(L, [](lua_State *L, void *p) {
            auto &data = *static_cast<Reference *>(p);
            if (!pushCoreReferences(L, data.owner))
                throw std::runtime_error("media: scheduler storage unavailable");
            lua_insert(L, -2);
            data.result = luaL_ref(L, -2);
            lua_pop(L, 1);
        }, &data, index, 1, 0);
        return data.result;
    }
    lua_State *lua = nullptr;
    int ref = LUA_NOREF;
    std::weak_ptr<SchedulerCore> core;
};

struct LocalTrack;
struct EndpointView {
    explicit EndpointView(std::shared_ptr<Endpoint> endpoint) : endpoint(std::move(endpoint)) {}
    const std::shared_ptr<Endpoint> endpoint;
    std::weak_ptr<BoundSession> owner;
    std::weak_ptr<LocalTrack> track;
    OwnerRef state_handler, error_handler, eof_handler, stats_handler;
    std::string seen_state;
    bool seen_error = false, seen_eof = false;
    std::uint64_t seen_stats = UINT64_MAX;
    Clock::time_point next_stats{};
};
struct LocalTrack {
    LocalTrack(std::shared_ptr<Track> track, std::weak_ptr<BoundSession> owner)
        : track(std::move(track)), owner(std::move(owner)) {}
    const std::shared_ptr<Track> track;
    std::weak_ptr<BoundSession> owner;
    std::shared_ptr<OwnerRef> callback;
    std::shared_ptr<EndpointView> current;
    OwnerRef state_handler, error_handler, format_handler, stats_handler;
    std::uint64_t seen_stats = UINT64_MAX;
    Clock::time_point next_stats{};
    std::string seen_state;
    bool seen_error = false;
    std::optional<std::pair<Format, unsigned>> seen_format;
    std::optional<RtcRemoteTrack> remote;
    std::uint64_t id = 0;
    bool retired = false, announced = false, screen_tx = false;
    std::uint64_t remove_registration = 0;
};

}

struct LossCounts {
    std::uint64_t drops = 0, underruns = 0, contention = 0, discontinuities = 0;
    std::uint64_t total() const { return drops + underruns + contention + discontinuities; }
    void add(const LossCounts &more) {
        drops += more.drops; underruns += more.underruns;
        contention += more.contention; discontinuities += more.discontinuities;
    }
};

struct BoundSession {
    const std::shared_ptr<Session> session;
    const std::weak_ptr<LuaMedia> owner;
    const internal::Route::Resource generation;
    std::vector<std::shared_ptr<LocalTrack>> tracks;
    std::atomic<bool> closing{false};
    bool started = false;
    bool closed() const { return closing || session->stopping(); }
    bool drained() const { return (rtc ? rtc->drained() : session->drained()) && running == 0; }
    unsigned running = 0;
    OwnerRef state_handler, added_handler, removed_handler, error_handler, stats_handler;
    std::string seen_state, seen_error;
    LossCounts retired_losses;
    std::uint64_t seen_stats = UINT64_MAX;
    Clock::time_point next_stats{};
    std::size_t added = 0, removed = 0;
    std::shared_ptr<Participation> rtc;
    std::vector<std::shared_ptr<LocalTrack>> retired_tracks;
    std::uint64_t last_track = 0, seen_status = UINT64_MAX, remove_registration = 0;
    ManagedStatePtr readiness;
    bool readiness_pinned = false;
    bool topology_overflow = false;
    std::shared_ptr<Presentation> presentation;
    ManagedStatePtr presentation_start, presentation_stop;
    std::uint64_t seen_presentation = 0;
    ~BoundSession() { session->stop(); }
};

namespace {
struct Task {
    std::shared_ptr<Endpoint> endpoint;
    std::shared_ptr<BoundSession> session;
    ManagedStatePtr state;
    FramePtr reserved;
};
}

class LuaMedia final : public std::enable_shared_from_this<LuaMedia> {
public:
    LuaMedia(lua_State *lua, std::shared_ptr<SchedulerCore> core, std::shared_ptr<OwnerWake> wake)
        : lua(lua), core(std::move(core)), wake(std::move(wake))
    {
        tasks.reserve(128);
        sessions.reserve(4);
    }

    ~LuaMedia() { shutdown(); }
    std::shared_ptr<BoundSession> create(Session::Driver driver)
    {
        if (closed || closing_client || !route || sessions.size() == 4)
            throw std::runtime_error("media: client closed or session limit");
        auto session = std::make_shared<Session>(budget, [signal = wake] { signal->publishRunnable(); },
                                                 driver);
        auto local = std::shared_ptr<BoundSession>(
            new BoundSession{session, weak_from_this(), route->resource()});
        native->add(session);
        sessions.push_back(local);
        return local;
    }

    void shutdown() noexcept;
    void prepare();
    void finish() noexcept;
    void retire(const std::shared_ptr<BoundSession> &session);
    void launch(const std::shared_ptr<BoundSession> &session,
                const std::shared_ptr<LocalTrack> &track, const std::shared_ptr<Endpoint> &ep);
    void notify(const std::shared_ptr<BoundSession> &session);
    void notifyRtc(const std::shared_ptr<BoundSession> &session);
    void syncTopology(const std::shared_ptr<BoundSession> &session);
    void settleReady(const std::shared_ptr<BoundSession> &session);
    void settlePresentation(const std::shared_ptr<BoundSession> &session);
    void notifyEndpoints();
    void notifyTrack(const std::shared_ptr<BoundSession> &session, const std::shared_ptr<LocalTrack> &track);
    bool notice(const std::shared_ptr<BoundSession> &session, const OwnerRef &slot,
                const std::function<void(lua_State *)> &value);

    lua_State *const lua;
    const std::weak_ptr<SchedulerCore> core;
    const std::shared_ptr<OwnerWake> wake;
    const std::shared_ptr<Budget> budget = clientBudget();
    const std::shared_ptr<NativeClient> native = std::make_shared<NativeClient>();
    std::shared_ptr<internal::Route> route;
    std::shared_ptr<RtcController> rtc;
    std::vector<std::shared_ptr<BoundSession>> sessions;
    std::vector<Task> tasks;
    std::vector<std::weak_ptr<EndpointView>> endpoints;
    bool closed = false, preparing = false, closing_client = false;
};

namespace {
void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

const char *localState(const BoundSession &session)
{
    return session.closed() ? "closed" : session.started ? "active" : "prepared";
}

void beginTask(lua_State *L, SchedulerCore &core, const OwnerRef &reference,
               int data, int info, ManagedStatePtr &pending, bool retain)
{
    reference.pushValue(L);
    auto task = core.task(L, -1, info, false);
    lua_pop(L, 1);
    try {
        if (!core.completeDeferred(L, task, data))
            throw std::runtime_error("media: scheduler detached");
    } catch (...) {
        core.cancel(task->request_id);
        throw;
    }
    if (retain) core.retainManagedState(task);
    pending = std::move(task);
}

void pushInfo(lua_State *L, const Frame &frame, const Format &configured)
{
    const auto &fmt = frame.video_format ? *frame.video_format : configured;
    lua_createtable(L, 0, 7);
    if (frame.video_format) integer(L, "rotation", frame.rotation);
    integer(L, "bytes", frame.bytes);
    integer(L, "frames", fmt.kind == Kind::Audio ? frame.bytes / 2 : 1);
    integer(L, "sequence", frame.sequence);
    integer(L, "timestamp_us", std::chrono::duration_cast<std::chrono::microseconds>(
        frame.timestamp.time_since_epoch()).count());
    integer(L, "enqueue_us", std::chrono::duration_cast<std::chrono::microseconds>(
        frame.enqueued.time_since_epoch()).count());
    pushFormat(L, fmt);
    lua_setfield(L, -2, "format");
}
}

void LuaMedia::launch(const std::shared_ptr<BoundSession> &session,
                      const std::shared_ptr<LocalTrack> &track, const std::shared_ptr<Endpoint> &ep)
{
    auto scheduler = core.lock();
    auto callback = track->callback;
    if (!scheduler || !callback || !callback->valid() || tasks.size() == tasks.capacity() ||
        !ep->beginCallback(Clock::now())) return;
    FramePtr input, reserved;
    if (ep->options.direction == Direction::Source && ep->options.policy == Policy::Sequential) {
        reserved = ep->reserve(ep->options.format.unit);
        if (!reserved) {
            ep->finishCallback(true, Clock::now());
            return;
        }
    }
    if (ep->options.direction == Direction::Sink) {
        input = ep->pull();
        if (!input) {
            ep->finishCallback(false, Clock::now());
            return;
        }
    }
    struct Arguments {
        LuaMedia &owner;
        Endpoint &endpoint;
        SchedulerCore &core;
        const OwnerRef &callback;
        Frame *input;
        ManagedStatePtr task;
    } args{*this, *ep, *scheduler, *callback, input.get(), {}};
    try {
        protectedLua(lua, [](lua_State *L, void *p) {
            auto &args = *static_cast<Arguments *>(p);
            const auto &fmt = args.endpoint.options.format;
            int info = 0;
            if (args.input) {
                lua_pushlstring(L, reinterpret_cast<const char *>(args.input->data.data()),
                                args.input->bytes);
                pushInfo(L, *args.input, fmt);
                info = lua_gettop(L);
            } else {
                lua_createtable(L, 0, 3);
                integer(L, "bytes", fmt.unit);
                integer(L, "frames", fmt.kind == Kind::Audio ? 480 : 1);
                pushFormat(L, fmt);
                lua_setfield(L, -2, "format");
            }
            beginTask(L, args.core, args.callback, info ? info - 1 : lua_gettop(L), info,
                      args.task, true);
            lua_pop(L, info ? 2 : 1);
        }, &args);
        tasks.push_back({ep, session, args.task, std::move(reserved)});
        ++session->running;
    } catch (...) {
        ep->finishCallback(false, Clock::now());
        ep->fail("callback_dispatch_error");
        throw;
    }
}

void LuaMedia::finish() noexcept
{
    auto scheduler = core.lock();
    if (!scheduler) return;
    const bool was_full = tasks.size() == tasks.capacity();
    for (auto it = tasks.begin(); it != tasks.end();) {
        auto task = *it;
        if (!isTerminalState(task.state)) { ++it; continue; }
        if (!task.endpoint) {
            --task.session->running;
            scheduler->releaseManagedState(task.state);
            it = tasks.erase(it);
            continue;
        }
        auto &ep = *task.endpoint;
        const auto now = Clock::now();
        bool wait = false;
        const auto top = lua_gettop(lua);
        if (ep.state() == State::Active) {
            if (task.state->status == ManagedStatus::Failed) {
                ep.fail("callback_error");
            } else if (ep.options.direction == Direction::Source) {
                try {
                    const auto n = scheduler->pushResult(lua, task.state);
                    if (n > 0 && lua_type(lua, top + 1) == LUA_TSTRING) {
                        std::size_t length = 0;
                        const char *value = lua_tolstring(lua, top + 1, &length);
                        require(ep.options.format.accepts(length), "media: invalid callback payload");
                        auto frame = task.reserved ? std::move(task.reserved) : ep.reserve(length);
                        if (!frame) {
                            ep.fail("buffer_budget");
                        } else {
                            frame->bytes = length;
                            if (ep.options.policy == Policy::Live) frame->timestamp = now;
                            std::memcpy(frame->data.data(), value, length);
                            if (length < ep.options.format.unit) ep.notePartial();
                            if (!ep.push(std::move(frame))) ep.fail("callback_enqueue_failed");
                        }
                    } else if (n == 2 && lua_isnil(lua, top + 1) &&
                               lua_type(lua, top + 2) == LUA_TSTRING) {
                        const std::string_view reason = lua_tostring(lua, top + 2);
                        if (reason == "wait") wait = true;
                        else if (reason == "eof") ep.eof();
                        else ep.fail("callback_result");
                    } else {
                        ep.fail("callback_result");
                    }
                } catch (...) {
                    ep.fail("callback_result");
                }
            }
        }
        lua_settop(lua, top);
        ep.finishCallback(wait, now);
        --task.session->running;
        scheduler->releaseManagedState(task.state);
        it = tasks.erase(it);
    }
    if (was_full && tasks.size() < tasks.capacity()) {
        wake->dispatch_room = true;
        wake->publish();
    }
}

bool LuaMedia::notice(const std::shared_ptr<BoundSession> &session, const OwnerRef &slot,
                      const std::function<void(lua_State *)> &value)
{
    auto scheduler = core.lock();
    if (!scheduler || tasks.size() == tasks.capacity()) return false;
    struct Args {
        SchedulerCore &scheduler;
        const OwnerRef &slot;
        const std::function<void(lua_State *)> &value;
        ManagedStatePtr task;
    } data{*scheduler, slot, value, {}};
    protectedLua(lua, [](lua_State *L, void *p) {
        auto &args = *static_cast<Args *>(p);
        args.value(L);
        beginTask(L, args.scheduler, args.slot, lua_gettop(L), 0, args.task, true);
        lua_pop(L, 1);
    }, &data);
    tasks.push_back({{}, session, data.task, {}});
    ++session->running;
    return true;
}

void LuaMedia::notify(const std::shared_ptr<BoundSession> &session)
{
    const char *state = localState(*session);
    if (session->state_handler.valid() && session->seen_state != state &&
        notice(session, session->state_handler, [state](lua_State *L) { lua_pushstring(L, state); }))
        session->seen_state = state;
    if (session->added_handler.valid() && session->added < session->tracks.size() &&
        notice(session, session->added_handler, [&](lua_State *L) {
            push(L, session->tracks[session->added], TrackName);
        })) ++session->added;
    if (session->closed() && (!session->added_handler.valid() || session->added == session->tracks.size()) &&
        session->removed_handler.valid() && session->removed < session->tracks.size() &&
        notice(session, session->removed_handler, [&](lua_State *L) {
            push(L, session->tracks[session->removed], TrackName);
        })) ++session->removed;
}

namespace {
void errorValue(lua_State *L, const std::string &message)
{
    lua_createtable(L, 0, 3);
    text(L, "_", "error");
    text(L, "source", "media");
    text(L, "message", message.c_str());
}
}

namespace {
LossCounts trackLosses(const LocalTrack &track)
{
    if (!track.current) return {0, 0, track.track->attachmentContention(), 0};
    const auto stats = track.current->endpoint->stats();
    return {stats.drops, stats.underruns, stats.contention, stats.discontinuities};
}

LossCounts sessionLosses(const BoundSession &session)
{
    auto totals = session.retired_losses;
    for (const auto &track : session.tracks) totals.add(trackLosses(*track));
    return totals;
}

void pushLosses(lua_State *L, const LossCounts &loss)
{
    lua_createtable(L, 0, 4);
    integer(L, "drops", loss.drops);
    integer(L, "underruns", loss.underruns);
    integer(L, "contention", loss.contention);
    integer(L, "discontinuities", loss.discontinuities);
}

void updateStatsInterest(const std::shared_ptr<LocalTrack> &track)
{
    if (!track->current) return;
    auto session = track->owner.lock();
    track->current->endpoint->observeStats(track->stats_handler.valid() ||
        track->current->stats_handler.valid() || (session && session->stats_handler.valid()));
}
}

void LuaMedia::notifyTrack(const std::shared_ptr<BoundSession> &session,
                           const std::shared_ptr<LocalTrack> &track)
{
    auto ep = track->track->endpoint();
    const auto *state = (session->closed() || track->retired) ? "closed" : ep ? stateName(ep->state()) : "idle";
    if (track->state_handler.valid() && track->seen_state != state &&
        notice(session, track->state_handler, [state](lua_State *L) { lua_pushstring(L, state); }))
        track->seen_state = state;
    const auto observed = track->track->observedFormat();
    if (track->format_handler.valid() && track->seen_format != observed &&
        notice(session, track->format_handler, [&](lua_State *L) {
            pushFormat(L, observed.first);
            integer(L, "rotation", observed.second);
        })) track->seen_format = observed;
    if (track->stats_handler.valid() && Clock::now() >= track->next_stats) {
        const auto loss = trackLosses(*track);
        if (loss.total() != track->seen_stats &&
            notice(session, track->stats_handler, [&](lua_State *L) { pushLosses(L, loss); })) {
            track->seen_stats = loss.total();
            track->next_stats = Clock::now() + std::chrono::milliseconds(100);
        }
    }
    if (track->error_handler.valid() && !track->seen_error && ep && ep->state() == State::Failed) {
        const auto message = ep->error();
        if (notice(session, track->error_handler, [&](lua_State *L) { errorValue(L, message); }))
            track->seen_error = true;
    }
}

void LuaMedia::notifyEndpoints()
{
    std::erase_if(endpoints, [](const auto &item) { return item.expired(); });
    for (const auto &item : endpoints) {
        const auto view = item.lock();
        if (!view) continue;
        const auto session = view->owner.lock();
        if (!session) continue;
        const auto state = view->endpoint->state();
        const auto *name = stateName(state);
        if (view->state_handler.valid() && view->seen_state != name &&
            notice(session, view->state_handler, [name](lua_State *L) { lua_pushstring(L, name); }))
            view->seen_state = name;
        if (view->error_handler.valid() && !view->seen_error && state == State::Failed) {
            const auto message = view->endpoint->error();
            if (notice(session, view->error_handler, [&](lua_State *L) { errorValue(L, message); }))
                view->seen_error = true;
        }
        if (view->eof_handler.valid() && !view->seen_eof && state == State::Eof &&
            notice(session, view->eof_handler, [](lua_State *L) { lua_pushliteral(L, "eof"); }))
            view->seen_eof = true;
        if (view->stats_handler.valid() && Clock::now() >= view->next_stats) {
            const auto stats = view->endpoint->stats();
            const auto loss = stats.drops + stats.underruns + stats.contention + stats.discontinuities;
            if (loss != view->seen_stats && notice(session, view->stats_handler, [&](lua_State *L) {
                lua_createtable(L, 0, 5);
                integer(L, "drops", stats.drops);
                integer(L, "underruns", stats.underruns);
                integer(L, "contention", stats.contention);
                integer(L, "discontinuities", stats.discontinuities);
                integer(L, "dropped_bytes", stats.dropped_bytes);
            })) {
                view->seen_stats = loss;
                view->next_stats = Clock::now() + std::chrono::milliseconds(100);
            }
        }
    }
}

namespace {
void pushPresentationState(lua_State *L, const PresentationStatus &status)
{
    lua_createtable(L, 0, 6);
    text(L, "lifecycle", phaseName(status.phase));
    text(L, "transport", connectionName(status.transport));
    boolean(L, "signaling_confirmed", status.signaling_confirmed);
    boolean(L, "engine_stopped", status.engine_stopped);
    boolean(L, "uncertain", status.uncertain);
    if (!status.error.empty()) {
        errorValue(L, status.error);
        lua_setfield(L, -2, "error");
    }
}

const char *groupModeName(GroupMode mode)
{
    switch (mode) {
    case GroupMode::Auto: return "auto";
    case GroupMode::Rtc: return "rtc";
    case GroupMode::Unified: return "broadcast_unified";
    case GroupMode::Unsupported: return "unsupported";
    }
    return "unsupported";
}

void pushRtcState(lua_State *L, const BoundSession &session)
{
    const auto status = session.rtc->status();
    lua_createtable(L, 0, 9);
    text(L, "lifecycle", phaseName(status.phase));
    text(L, "transport", connectionName(status.transport));
    text(L, "remote_cleanup", remoteEndName(status.remote));
    text(L, "close_reply", closeReplyName(status.close_reply));
    integer(L, "id", status.id);
    boolean(L, "signaling_confirmed", status.signaling_confirmed);
    boolean(L, "ready", status.was_ready);
    boolean(L, "engine_stopped", status.engine_stopped);
    boolean(L, "muted", status.muted);
    boolean(L, "topology_overflow", session.topology_overflow || status.topology_dropped > 0);
    integer(L, "topology_dropped", status.topology_dropped);
    if (status.kind == RtcKind::Group) {
        text(L, "requested_mode", groupModeName(session.rtc->options.mode));
        text(L, "negotiated_mode", groupModeName(status.negotiated));
        text(L, "effective_mode", groupModeName(status.effective));
        if (status.effective == GroupMode::Unified) {
            const auto stats = session.rtc->broadcast()->stats();
            boolean(L, "live_edge_available", stats.edges > 0);
            boolean(L, "segments_available", stats.segments > 0);
        }
    }
    if (const auto crypto = session.rtc->crypto())
        boolean(L, "crypto_ready", crypto->available());
    if (session.presentation) {
        pushPresentationState(L, session.presentation->status());
        lua_setfield(L, -2, "presentation");
    }
    if (!status.error.empty()) {
        errorValue(L, status.error);
        lua_setfield(L, -2, "error");
    }
}
}

void LuaMedia::syncTopology(const std::shared_ptr<BoundSession> &session)
{
    if (!session->rtc) return;
    if (session->rtc->media->stopping()) return;
    const auto remote = session->rtc->remoteTracks();
    const auto unified = session->rtc->status().effective == GroupMode::Unified;
    std::erase_if(session->tracks, [&](const auto &handle) {
        if (handle->screen_tx) {
            if (session->presentation && handle->track == session->presentation->track) {
                const auto phase = session->presentation->status().phase;
                if (phase != Phase::Closing && phase != Phase::Closed && phase != Phase::Failed) return false;
            }
        } else if (!(unified && handle->track->direction == Direction::Source)) {
            if (!handle->remote) return false;
            const auto observer = std::find_if(remote.begin(), remote.end(), [&](const auto &entry) {
                return entry.track == handle->track;
            });
            if (observer != remote.end()) { handle->remote = *observer; return false; }
        }
        handle->retired = true;
        session->retired_losses.add(trackLosses(*handle));
        handle->remove_registration = session->remove_registration;
        handle->callback.reset();
        if (session->retired_tracks.size() < 128) session->retired_tracks.push_back(handle);
        else session->topology_overflow = true;
        return true;
    });
    for (const auto &entry : remote) {
        if (std::none_of(session->tracks.begin(), session->tracks.end(), [&](const auto &handle) {
                return handle->track == entry.track;
            })) {
            auto handle = std::make_shared<LocalTrack>(entry.track, session);
            handle->id = ++session->last_track;
            handle->remote = entry;
            session->tracks.push_back(std::move(handle));
        }
    }
}

void LuaMedia::settleReady(const std::shared_ptr<BoundSession> &session)
{
    if (!session->readiness_pinned) return;
    auto scheduler = core.lock();
    if (!scheduler) return;
    const auto state = session->rtc->status();
    if (!state.was_ready && state.phase != Phase::Closed && state.phase != Phase::Failed &&
        !(state.phase == Phase::Closing && !state.error.empty())) return;
    if (state.was_ready) lua_pushboolean(lua, 1);
    else errorValue(lua, state.error.empty() ? "RTC session closed before readiness" : state.error);
    scheduler->completeLocal(lua, session->readiness, -1);
    lua_pop(lua, 1);
    scheduler->releaseManagedState(session->readiness);
    session->readiness_pinned = false;
}

void LuaMedia::settlePresentation(const std::shared_ptr<BoundSession> &session)
{
    if (!session->presentation) return;
    auto scheduler = core.lock();
    if (!scheduler) return;
    const auto state = session->presentation->status();
    const auto complete = [&](ManagedStatePtr &request, bool success, const char *reason) {
        if (!request) return;
        if (success) lua_pushboolean(lua, 1);
        else errorValue(lua, state.error.empty() ? reason : state.error);
        scheduler->completeLocal(lua, request, -1);
        lua_pop(lua, 1);
        scheduler->releaseManagedState(request);
        request.reset();
    };
    const bool terminal = state.phase == Phase::Closed || state.phase == Phase::Failed;
    if (state.phase == Phase::Active) complete(session->presentation_start, true, "");
    if (terminal || state.phase == Phase::Closing)
        complete(session->presentation_start, false, "presentation stopped before readiness");
    if (terminal && (state.engine_stopped || state.uncertain))
        complete(session->presentation_stop, state.engine_stopped && !state.uncertain,
                 "presentation cleanup not confirmed");
}

void LuaMedia::notifyRtc(const std::shared_ptr<BoundSession> &session)
{
    const auto status = session->rtc->status();
    const auto presentation_serial = session->presentation ? session->presentation->status().serial : 0;
    if (session->state_handler.valid() && (session->seen_status != status.serial ||
        presentation_serial != session->seen_presentation) &&
        notice(session, session->state_handler, [&](lua_State *L) { pushRtcState(L, *session); })) {
        session->seen_status = status.serial;
        session->seen_presentation = presentation_serial;
    }

    if (session->error_handler.valid() && !status.error.empty() && session->seen_error != status.error &&
        notice(session, session->error_handler, [&](lua_State *L) { errorValue(L, status.error); }))
        session->seen_error = status.error;
    if (session->stats_handler.valid() && Clock::now() >= session->next_stats) {
        const auto loss = sessionLosses(*session);
        if (loss.total() != session->seen_stats &&
            notice(session, session->stats_handler, [&](lua_State *L) { pushLosses(L, loss); })) {
            session->seen_stats = loss.total();
            session->next_stats = Clock::now() + std::chrono::milliseconds(100);
        }
    }
    for (const auto &track : session->tracks) {
        notifyTrack(session, track);
        if (!session->closed() && session->added_handler.valid() && !track->announced &&
            notice(session, session->added_handler, [&](lua_State *L) { push(L, track, TrackName); }))
            track->announced = true;
    }
    for (auto it = session->retired_tracks.begin(); it != session->retired_tracks.end();) {
        const auto &track = *it;
        notifyTrack(session, track);
        if (track->state_handler.valid() && track->seen_state != "closed") { ++it; continue; }
        if (session->removed_handler.valid() && track->remove_registration == session->remove_registration &&
            !notice(session, session->removed_handler, [&](lua_State *L) { push(L, track, TrackName); })) {
            ++it;
            continue;
        }
        it = session->retired_tracks.erase(it);
    }
}

void LuaMedia::retire(const std::shared_ptr<BoundSession> &value)
{
    if (value->rtc) {
        if (!rtc->close(value->rtc)) throw std::runtime_error("media: RTC close was not admitted");
        return;
    }
    if (value->closing.exchange(true)) return;
    route->revoke(value->generation);
    value->session->stop();
    for (auto &track : value->tracks) track->callback.reset();
    wake->publish();
}

void LuaMedia::prepare()
{
    if (closed || preparing) return;
    preparing = true;
    wake->ready->store(false);
    try {
        finish();
        notifyEndpoints();
        for (auto it = sessions.begin(); it != sessions.end();) {
            auto session = *it;
            if (session->rtc) {
                syncTopology(session);
                settleReady(session);
                settlePresentation(session);
                const auto state = session->rtc->status();
                if (session->closed() && !session->closing.exchange(true)) {
                    for (auto &track : session->tracks) {
                        track->retired = true;
                        session->retired_losses.add(trackLosses(*track));
                        track->remove_registration = session->remove_registration;
                        track->callback.reset();
                        session->retired_tracks.push_back(track);
                    }
                    session->tracks.clear();
                }
                notifyRtc(session);
                const auto presentation_serial = session->presentation ? session->presentation->status().serial : 0;
                if (session->drained() && session->retired_tracks.empty() &&
                    (!session->state_handler.valid() ||
                     (session->seen_status == state.serial && session->seen_presentation == presentation_serial)) &&
                    (!session->error_handler.valid() || session->seen_error == state.error)) {
                    native->remove(session->session);
                    session->state_handler.reset();
                    session->added_handler.reset();
                    session->removed_handler.reset();
                    session->error_handler.reset();
                    session->stats_handler.reset();
                    it = sessions.erase(it);
                    continue;
                }
                if (!session->closed() && state.phase == Phase::Active) {
                    for (const auto &track : session->tracks)
                        if (auto endpoint = track->track->endpoint()) launch(session, track, endpoint);
                }
                ++it;
                continue;
            }
            if (session->closed() && !session->closing) retire(session);
            notify(session);
            for (const auto &track : session->tracks) notifyTrack(session, track);
            if (session->closed()) {
                const bool notice = (session->removed_handler.valid() &&
                    session->removed < session->tracks.size()) || (session->added_handler.valid() &&
                    session->added < session->tracks.size());
                if (notice && tasks.size() < tasks.capacity()) wake->publish();
                const bool terminal_state = session->state_handler.valid() &&
                    session->seen_state != localState(*session);
                const bool terminal_track = std::any_of(session->tracks.begin(), session->tracks.end(),
                    [](const auto &track) {
                        return track->state_handler.valid() && track->seen_state != "closed";
                    });
                if (session->drained() && !notice && !terminal_state && !terminal_track) {
                    native->remove(session->session);
                    session->state_handler.reset();
                    session->added_handler.reset();
                    session->removed_handler.reset();
                    for (auto &track : session->tracks) {
                        track->state_handler.reset();
                        track->error_handler.reset();
                        track->format_handler.reset();
                    }
                    it = sessions.erase(it);
                    continue;
                }
            } else {
                if (session->added_handler.valid() && session->added < session->tracks.size() &&
                    tasks.size() < tasks.capacity()) wake->publish();
                if (session->started) for (const auto &track : session->tracks)
                    if (auto endpoint = track->track->endpoint()) launch(session, track, endpoint);
            }
            ++it;
        }
        wake->dispatch_room = tasks.size() < tasks.capacity();
    } catch (...) {
        preparing = false;
        throw;
    }
    preparing = false;
}

void LuaMedia::shutdown() noexcept
{
    if (closed) return;
    closed = true;
    if (route) route->close(internal::LocalState::Revoked);
    native->stop();
    if (auto scheduler = core.lock()) {
        for (const auto &task : tasks) {
            if (task.endpoint) task.endpoint->finishCallback(false, Clock::now());
            --task.session->running;
            scheduler->releaseManagedState(task.state);
        }
    }
    tasks.clear();
    for (const auto &session : sessions) {
        session->closing = true;
        if (auto scheduler = core.lock()) {
            for (const auto &request : {session->presentation_start, session->presentation_stop}) {
                if (request) scheduler->releaseManagedState(request);
            }
        }
        session->presentation_start.reset();
        session->presentation_stop.reset();
        if (session->readiness_pinned)
            if (auto scheduler = core.lock()) {
                scheduler->releaseManagedState(session->readiness);
                session->readiness_pinned = false;
            }
        for (const auto &track : session->tracks) {
            track->callback.reset();
            track->state_handler.reset();
            track->error_handler.reset();
            track->format_handler.reset();
            track->stats_handler.reset();
        }
        session->state_handler.reset();
        session->added_handler.reset();
        session->removed_handler.reset();
        session->error_handler.reset();
        session->stats_handler.reset();
    }
    for (const auto &weak : endpoints) if (const auto view = weak.lock()) {
        view->state_handler.reset();
        view->error_handler.reset();
        view->eof_handler.reset();
        view->stats_handler.reset();
    }
    endpoints.clear();
    sessions.clear();
    wake->dispatch_room = false;
    wake->ready->store(false);
}

std::shared_ptr<LuaMedia> createBinding(lua_State *L, std::shared_ptr<SchedulerCore> core,
                                       std::shared_ptr<OwnerWake> wake)
{
    return std::make_shared<LuaMedia>(L, std::move(core), std::move(wake));
}

std::function<void()> nativeStop(const std::shared_ptr<LuaMedia> &context)
{
    return [weak = std::weak_ptr(context->native)] {
        if (auto client = weak.lock()) client->stop();
    };
}
internal::Route::Options rtcRouteOptions(const std::shared_ptr<LuaMedia> &context, RtcController::Send sender)
{
    auto controller = std::make_shared<RtcController>(std::move(sender),
        [wake = context->wake] { wake->publish(); }, RtcController::Engines{});
    context->rtc = controller;
    auto stop = nativeStop(context);
    internal::Route::Options options;
    using K = internal::UpdateKind;
    for (auto kind : {K::Call, K::CallSignal, K::GroupCall, K::GroupParticipant, K::GroupMembership})
        options.interests |= internal::Route::interest(kind);
    options.update_capacity = 192;
    options.lanes[static_cast<std::size_t>(internal::Lane::Crypto)] = {12, 2 * 1024 * 1024};
    options.lanes[static_cast<std::size_t>(internal::Lane::Broadcast)] = {3, 3 * (max_stream_part + 4096)};
    options.accepts_update = [controller](const auto &update) { return controller->acceptsUpdate(update); };
    options.reject_update = [controller](const auto &update) { return controller->rejectUpdate(update); };
    options.invalidate_media = [controller](const auto &update) { controller->observeCrypto(update); };
    options.observe = [controller](const auto &update) { controller->observe(update); };
    options.on_close = [controller, stop](auto reason) { controller->shutdown(reason); stop(); };
    options.on_settled = [wake = context->wake] { wake->publish(); };
    return options;
}

void bindRoute(const std::shared_ptr<LuaMedia> &context, std::shared_ptr<internal::Route> route)
{
    context->route = std::move(route);
    if (context->rtc) context->rtc->bind(context->route);
}
void prepare(const std::shared_ptr<LuaMedia> &context) { if (context) context->prepare(); }
void finish(const std::shared_ptr<LuaMedia> &context) noexcept { if (context && !context->closed) context->finish(); }
void closeBeforeTransport(const std::shared_ptr<LuaMedia> &context)
{
    if (!context || context->closed || context->closing_client) return;
    context->closing_client = true;
    if (!context->rtc || !context->route) return;
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    for (const auto &session : context->sessions)
        if (session->rtc && !session->rtc->drained())
            context->rtc->close(session->rtc);
    const auto pending = [&] {
        return std::any_of(context->sessions.begin(), context->sessions.end(),
            [](const auto &s) { return s->rtc && !s->rtc->drained(); });
    };
    // Only the native actor and receiver make progress here. No Lua work is run
    // and no new managed participation can be admitted after close begins.
    while (pending() && context->route->status().state == internal::LocalState::Open &&
           Clock::now() < deadline)
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + std::chrono::milliseconds(5)));
}

void close(const std::shared_ptr<LuaMedia> &context) noexcept { if (context) context->shutdown(); }
int pushContext(lua_State *L, const std::shared_ptr<LuaMedia> &context)
{
    // The facade is the owner, even if a Lua context handle outlives it.
    push(L, context, ContextName);
    return 1;
}

namespace {
template<int (*method)(lua_State *)>
int checkedCall(lua_State *L) { return tdlua_binding::protected_call(L, [&] { return method(L); }); }

int endpointNew(lua_State *L)
{
    if (!lua_istable(L, 1)) throw std::invalid_argument("media: expected endpoint options");
    Options options;
    options.direction = lua_tointeger(L, lua_upvalueindex(2)) ? Direction::Sink : Direction::Source;
    const auto kind = lua_tointeger(L, lua_upvalueindex(1)) ? Kind::Video : Kind::Audio;
    const auto file = stringField(L, 1, "file");
    const auto fifo = stringField(L, 1, "fifo");
    lua_getfield(L, 1, "callback");
    const int callback = lua_gettop(L);
    if (!lua_isnil(L, callback) && !lua_isfunction(L, callback))
        throw std::invalid_argument("media: callback must be a function");
    if (int(!file.empty()) + int(!fifo.empty()) + int(lua_isfunction(L, callback)) != 1)
        throw std::invalid_argument("media: choose one file, fifo or callback");
    options.context = !file.empty() ? Context::File : !fifo.empty() ? Context::Fifo : Context::Callback;
    options.path = !file.empty() ? file : fifo;
    options.loop = flag(L, 1, "loop");
    options.follow_symlinks = flag(L, 1, "follow_symlinks");
    if (options.loop && (options.context != Context::File || options.direction != Direction::Source))
        throw std::invalid_argument("media: loop is available for file sources");
    options.policy = options.context == Context::Callback ? Policy::Live :
        options.direction == Direction::Sink && options.context == Context::File ? Policy::Integrity :
        Policy::Sequential;
    const auto mode = stringField(L, 1, "mode");
    if (mode == "live") options.policy = Policy::Live;
    else if (mode == "sequential" && options.policy != Policy::Integrity) options.policy = Policy::Sequential;
    else if (!mode.empty()) throw std::invalid_argument("media: invalid endpoint mode");
    const auto overflow = stringField(L, 1, "on_overflow");
    if (overflow == "drop_oldest" && options.direction == Direction::Sink) options.policy = Policy::Live;
    else if (!overflow.empty()) throw std::invalid_argument("media: invalid overflow policy");
    lua_getfield(L, 1, "format");
    options.dynamic_video = kind == Kind::Video && options.direction == Direction::Sink &&
        options.context == Context::Callback;
    options.format = options.dynamic_video && lua_isnil(L, -1)
        ? Format::video(640, 360, 30) : format(L, -1, kind);
    lua_pop(L, 1);
    lua_getfield(L, 1, "buffering");
    if (!lua_isnil(L, -1)) {
        if (!lua_istable(L, -1)) throw std::invalid_argument("media: expected buffering table");
        const auto policy = stringField(L, -1, "mode");
        if (policy != "fixed" && policy != "auto" && !policy.empty())
            throw std::invalid_argument("media: invalid buffering mode");
        options.fixed = policy == "fixed";
        const auto rate = kind == Kind::Audio ? 100u : options.format.fps;
        const auto ms = count(L, -1, "duration_ms");
        if (ms > 1000) throw std::invalid_argument("media: duration_ms exceeds supported maximum");
        options.target = (ms * rate + 999) / 1000;
        options.capacity = count(L, -1, "capacity");
    }
    lua_pop(L, 1);
    auto endpoint = std::make_shared<Endpoint>(std::move(options));
    push(L, std::make_shared<EndpointView>(std::move(endpoint)), EndpointName);
    lua_newtable(L);
    lua_pushvalue(L, callback);
    lua_setfield(L, -2, "io");
    tdlua_lua_set_value_uservalue(L, -2);
    return 1;
}

int endpointState(lua_State *L)
{
    const auto &ep = handle<EndpointView>(L, 1, EndpointName)->endpoint;
    lua_pushstring(L, stateName(ep->state()));
    return 1;
}

int endpointStats(lua_State *L)
{
    const auto &ep = handle<EndpointView>(L, 1, EndpointName)->endpoint;
    auto stats = ep->stats();
    lua_createtable(L, 0, 14);
    integer(L, "accepted", stats.accepted);
    integer(L, "consumed", stats.consumed);
    integer(L, "drops", stats.drops);
    integer(L, "dropped_bytes", stats.dropped_bytes);
    integer(L, "underruns", stats.underruns);
    integer(L, "contention", stats.contention);
    integer(L, "discontinuities", stats.discontinuities);
    integer(L, "partial", stats.partial);
    integer(L, "queued", stats.queued);
    integer(L, "native_bytes", stats.bytes);
    integer(L, "peak", stats.peak);
    integer(L, "target", stats.target);
    integer(L, "capacity", ep->options.capacity);
    integer(L, "service_us", stats.service_us);
    boolean(L, "callback_pending", stats.callback_pending);
    if (ep->state() == State::Failed) {
        lua_createtable(L, 0, 3);
        text(L, "_", "error");
        text(L, "source", "media");
        text(L, "message", ep->error().c_str());
        lua_setfield(L, -2, "error");
    }
    return 1;
}

int endpointFormat(lua_State *L) { pushFormat(L, handle<EndpointView>(L, 1, EndpointName)->endpoint->options.format); return 1; }
int endpointClose(lua_State *L)
{
    const auto &view = handle<EndpointView>(L, 1, EndpointName);
    view->endpoint->close();
    if (auto session = view->owner.lock())
        if (auto owner = session->owner.lock()) owner->wake->publish();
    return 0;
}

const char *trackRole(const LocalTrack &, const BoundSession &);
int trackFormat(lua_State *L)
{
    auto &track = *handle<LocalTrack>(L, 1, TrackName);
    if (auto session = track.owner.lock())
        if (auto owner = session->owner.lock()) owner->syncTopology(session);
    const auto observed = track.track->observedFormat();
    pushFormat(L, observed.first);
    integer(L, "rotation", observed.second);
    text(L, "direction", track.track->direction == Direction::Source ? "tx" : "rx");
    integer(L, "id", track.id);
    if (auto session = track.owner.lock()) text(L, "role", trackRole(track, *session));
    if (track.remote && track.remote->participant.owner.id) {
        lua_createtable(L, 0, 2);
        text(L, "kind", track.remote->participant.owner.kind == Sender::Kind::User ? "user" : "chat");
        integer(L, "id", track.remote->participant.owner.id);
        lua_setfield(L, -2, "participant");
        boolean(L, "desired_subscription", track.remote->desired.has_value());
        boolean(L, "applied_subscription", track.remote->applied.has_value());
        boolean(L, "subscription_pending", track.remote->subscription_pending);
        integer(L, "subscription_revision", track.remote->applied_revision);
        boolean(L, "observed_frames", !track.remote->subscription_pending && track.remote->applied &&
            track.track->observedFrames() > track.remote->observation_start);
    }
    return 1;
}

void attachEndpoint(lua_State *L, const std::shared_ptr<LocalTrack> &track, int attachment, Direction direction)
{
    auto owner = track->owner.lock();
    require(owner && !owner->closed() && !track->retired && track->track->direction == direction,
            "media: attachment direction mismatch or session closed");
    std::shared_ptr<Endpoint> ep;
    std::shared_ptr<EndpointView> view;
    std::shared_ptr<OwnerRef> callback;
    OwnerRef state_cb, error_cb, eof_cb, stats_cb;
    auto ctx = owner->owner.lock();
    require(ctx && !ctx->closed, "media: client closed");
    if (!lua_isnoneornil(L, attachment)) {
        view = handle<EndpointView>(L, attachment, EndpointName);
        ep = view->endpoint;
        std::erase_if(ctx->endpoints, [](const auto &item) { return item.expired(); });
        require(ctx->endpoints.size() < 128, "media: endpoint observation limit");
        ctx->endpoints.reserve(ctx->endpoints.size() + 1);
        tdlua_lua_get_value_uservalue(L, attachment);
        auto scheduler = ctx->core.lock();
        auto load = [&](const char *name, OwnerRef &target) {
            lua_getfield(L, -1, name);
            if (lua_isfunction(L, -1)) target.replace(L, lua_gettop(L), scheduler);
            lua_pop(L, 1);
        };
        if (ep->options.context == Context::Callback) {
            callback = std::make_shared<OwnerRef>();
            load("io", *callback);
            require(callback->valid(), "media: callback unavailable");
        }
        load("state", state_cb);
        load("error", error_cb);
        load("eof", eof_cb);
        load("stats", stats_cb);
        lua_pop(L, 1);
    }
    require(track->track->attach(ep, owner->session->budget()),
            "media: incompatible or consumed attachment");
    track->callback = std::move(callback);
    track->current = view;
    track->seen_error = false;
    if (view) {
        view->owner = owner;
        view->track = track;
        view->state_handler = std::move(state_cb);
        view->error_handler = std::move(error_cb);
        view->eof_handler = std::move(eof_cb);
        view->stats_handler = std::move(stats_cb);
        ctx->endpoints.emplace_back(view);
        ep->observeState(true);
        updateStatsInterest(track);
    }
    ctx->wake->publish();
}
int trackAttach(lua_State *L, Direction direction)
{
    attachEndpoint(L, handle<LocalTrack>(L, 1, TrackName), 2, direction);
    lua_pushboolean(L, 1);
    return 1;
}
int setSource(lua_State *L) { return trackAttach(L, Direction::Source); }
int setSink(lua_State *L) { return trackAttach(L, Direction::Sink); }

int endpointEvent(lua_State *L, std::string_view event, int cb)
{
    auto view = handle<EndpointView>(L, 1, EndpointName);
    if (cb) require(lua_isfunction(L, cb), "media: expected handler");
    require(event == "state" || event == "eof" || event == "error" || event == "stats",
            "media: unknown endpoint event");
    auto &ref = event == "state" ? view->state_handler : event == "eof" ? view->eof_handler :
        event == "error" ? view->error_handler : view->stats_handler;
    const auto session = view->owner.lock();
    const auto owner = session ? session->owner.lock() : nullptr;
    if (owner && !owner->closed) ref.replace(L, cb, owner->core.lock());
    tdlua_lua_get_value_uservalue(L, 1);
    if (cb) lua_pushvalue(L, cb);
    else lua_pushnil(L);
    lua_setfield(L, -2, event.data());
    lua_pop(L, 1);
    if (event == "state") view->seen_state.clear();
    if (event == "eof") view->seen_eof = false;
    if (event == "error") view->seen_error = false;
    if (event == "stats") {
        view->seen_stats = UINT64_MAX;
        view->next_stats = {};
        if (auto track = view->track.lock()) updateStatsInterest(track);
    }
    if (owner && !owner->closed) owner->wake->publish();
    return 0;
}
int endpointOn(lua_State *L) { const char *p = lua_tostring(L, 2); return endpointEvent(L, p ? p : "", 3); }
int endpointOff(lua_State *L) { const char *p = lua_tostring(L, 2); return endpointEvent(L, p ? p : "", 0); }
int endpointStateOn(lua_State *L) { return endpointEvent(L, "state", 2); }
int endpointErrorOn(lua_State *L) { return endpointEvent(L, "error", 2); }
int endpointEofOn(lua_State *L) { return endpointEvent(L, "eof", 2); }
int endpointStatsOn(lua_State *L) { return endpointEvent(L, "stats", 2); }

int trackEvent(lua_State *L, std::string_view event, int cb)
{
    auto track = handle<LocalTrack>(L, 1, TrackName);
    if (cb) require(lua_isfunction(L, cb), "media: expected handler");
    require(event == "state" || event == "format" || event == "error" || event == "stats",
            "media: unknown track event");
    auto session = track->owner.lock();
    auto owner = session ? session->owner.lock() : nullptr;
    require(owner && !owner->closed, "media: client closed");
    if (std::find(owner->sessions.begin(), owner->sessions.end(), session) == owner->sessions.end()) {
        if (!cb) return 0;
        require(owner->sessions.size() < 4, "media: track notification limit");
        owner->sessions.push_back(session);
    }
    auto &ref = event == "state" ? track->state_handler :
        event == "format" ? track->format_handler :
        event == "error" ? track->error_handler : track->stats_handler;
    ref.replace(L, cb, owner->core.lock());
    if (event == "state") track->seen_state.clear();
    if (event == "format") track->seen_format.reset();
    if (event == "error") track->seen_error = false;
    if (event == "stats") { track->seen_stats = UINT64_MAX; track->next_stats = {}; updateStatsInterest(track); }
    owner->wake->publish();
    return 0;
}
int trackOn(lua_State *L) { const char *p = lua_tostring(L, 2); return trackEvent(L, p ? p : "", 3); }
int trackOff(lua_State *L) { const char *p = lua_tostring(L, 2); return trackEvent(L, p ? p : "", 0); }
int trackStateOn(lua_State *L) { return trackEvent(L, "state", 2); }
int trackFormatOn(lua_State *L) { return trackEvent(L, "format", 2); }
int trackErrorOn(lua_State *L) { return trackEvent(L, "error", 2); }
int trackStatsOn(lua_State *L) { return trackEvent(L, "stats", 2); }

#ifdef TDLUA_TESTING
int sessionAdd(lua_State *L)
{
    auto value = handle<BoundSession>(L, 1, SessionName);
    const auto *kind = lua_tostring(L, 2);
    require(kind && (std::string_view(kind) == "audio" || std::string_view(kind) == "video"),
            "media: expected audio or video");
    require(!value->closed(), "media: session closed");
    const auto fmt = format(L, 3, std::string_view(kind) == "audio" ? Kind::Audio : Kind::Video);
    auto pair = value->session->add(fmt);
    value->tracks.push_back(std::make_shared<LocalTrack>(pair.tx, value));
    push(L, value->tracks.back(), TrackName);
    value->tracks.push_back(std::make_shared<LocalTrack>(pair.rx, value));
    push(L, value->tracks.back(), TrackName);
    if (auto owner = value->owner.lock()) owner->wake->publish();
    return 2;
}

int sessionStart(lua_State *L)
{
    const auto &session = handle<BoundSession>(L, 1, SessionName);
    require(!session->rtc && startSession(session), "media: cannot start session");
    lua_pushboolean(L, 1);
    return 1;
}

#endif

int sessionStop(lua_State *L)
{
    auto session = handle<BoundSession>(L, 1, SessionName);
    if (auto owner = session->owner.lock()) owner->retire(session);
    else session->session->stop();
    return 0;
}

int sessionState(lua_State *L)
{
    const auto &session = *handle<BoundSession>(L, 1, SessionName);
    if (session.rtc) pushRtcState(L, session);
    else lua_pushstring(L, localState(session));
    return 1;
}

int sessionDrained(lua_State *L)
{
    auto &session = *handle<BoundSession>(L, 1, SessionName);
    lua_pushboolean(L, session.closed() && session.drained());
    return 1;
}

int sessionTracks(lua_State *L)
{
    const auto &held = handle<BoundSession>(L, 1, SessionName);
    if (auto owner = held->owner.lock()) owner->syncTopology(held);
    const auto &session = *held;
    lua_createtable(L, session.closed() ? 0 : session.tracks.size(), 0);
    if (!session.closed()) {
        int index = 0;
        for (const auto &track : session.tracks) { push(L, track, TrackName); lua_rawseti(L, -2, ++index); }
    }
    return 1;
}

int sessionId(lua_State *L)
{
    const auto &s = handle<BoundSession>(L, 1, SessionName);
    const int id = s->rtc ? s->rtc->status().id : 0;
    if (id) lua_pushinteger(L, id);
    else lua_pushnil(L);
    return 1;
}

int sessionKind(lua_State *L)
{
    const auto &s = handle<BoundSession>(L, 1, SessionName);
    lua_pushstring(L, !s->rtc ? "local" : rtcKindName(s->rtc->status().kind));
    return 1;
}

int sessionReady(lua_State *L)
{
    auto s = handle<BoundSession>(L, 1, SessionName);
    auto owner = s->owner.lock();
    auto scheduler = owner ? owner->core.lock() : nullptr;
    require(s->rtc && scheduler, "media: session has no RTC readiness");
    if (!s->readiness) {
        s->readiness = scheduler->future(true);
        scheduler->retainManagedState(s->readiness);
        s->readiness_pinned = true;
        owner->settleReady(s);
    }
    pushManagedHandle(L, s->readiness, "tdlua.future");
    return 1;
}

int sessionStartPresentation(lua_State *L)
{
    auto session = handle<BoundSession>(L, 1, SessionName);
    auto owner = session->owner.lock();
    auto scheduler = owner ? owner->core.lock() : nullptr;
    require(session->rtc && !session->closed() && scheduler && session->rtc->status().kind == RtcKind::Group &&
            session->rtc->status().effective != GroupMode::Unified &&
            session->rtc->options.mode != GroupMode::Unified,
            "media: presentation requires a group RTC session");
    require(lua_istable(L, 2), "media: expected presentation options");
    if (session->presentation) {
        const auto previous = session->presentation->status();
        require((previous.phase == Phase::Closed || previous.phase == Phase::Failed) &&
            previous.engine_stopped && !previous.uncertain, "media: previous presentation is not drained");
        owner->settlePresentation(session);
        owner->syncTopology(session);
    }
    lua_getfield(L, 2, "source");
    const auto &source = handle<EndpointView>(L, -1, EndpointName);
    require(source->endpoint->options.format.kind == Kind::Video &&
        source->endpoint->options.direction == Direction::Source, "media: presentation expects a video source");

    const auto track = addEngineTrack(session, source->endpoint->options.format, Direction::Source);
    auto local = session->tracks.back();
    local->screen_tx = true;
    try {
        attachEndpoint(L, local, lua_gettop(L), Direction::Source);
        auto presentation = std::make_shared<Presentation>(track);
        auto request = scheduler->future(true);
        scheduler->retainManagedState(request);
        try {
            require(owner->rtc->startPresentation(session->rtc, presentation), "media: presentation was not admitted");
        } catch (...) {
            scheduler->releaseManagedState(request);
            throw;
        }
        session->presentation = std::move(presentation);
        session->presentation_start = request;
        session->seen_presentation = 0;
        lua_pop(L, 1);
        pushManagedHandle(L, request, "tdlua.future");
        return 1;
    } catch (...) {
        session->session->retire(track);
        session->tracks.pop_back();
        throw;
    }
}

int sessionStopPresentation(lua_State *L)
{
    auto session = handle<BoundSession>(L, 1, SessionName);
    auto owner = session->owner.lock();
    auto scheduler = owner ? owner->core.lock() : nullptr;
    require(session->rtc && scheduler && session->presentation, "media: no presentation");
    if (!session->presentation_stop) {
        auto request = scheduler->future(true);
        scheduler->retainManagedState(request);
        try {
            const auto state = session->presentation->status();
            if (state.phase != Phase::Closed && state.phase != Phase::Failed)
                require(owner->rtc->stopPresentation(session->rtc, session->presentation),
                        "media: presentation stop was not admitted");
        } catch (...) {
            scheduler->releaseManagedState(request);
            throw;
        }
        session->presentation_stop = request;
        owner->settlePresentation(session);
        pushManagedHandle(L, request, "tdlua.future");
    } else pushManagedHandle(L, session->presentation_stop, "tdlua.future");
    return 1;
}

int sessionPresentationState(lua_State *L)
{
    auto session = handle<BoundSession>(L, 1, SessionName);
    if (session->presentation) pushPresentationState(L, session->presentation->status());
    else lua_pushnil(L);
    return 1;
}

int sessionTransport(lua_State *L)
{
    const auto &s = handle<BoundSession>(L, 1, SessionName);
    if (!s->rtc) lua_pushnil(L);
    else lua_pushstring(L, connectionName(s->rtc->status().transport));
    return 1;
}

int sessionMute(lua_State *L)
{
    auto session = handle<BoundSession>(L, 1, SessionName);
    auto owner = session->owner.lock();
    require(lua_isboolean(L, 2), "media: expected mute boolean");
    require(owner && session->rtc && !session->closed() &&
            owner->rtc->setPrivateMute(session->rtc, lua_toboolean(L, 2)),
            "media: use the TDLib participant mute API for group RTC");
    lua_pushboolean(L, 1);
    return 1;
}

int sessionCapabilities(lua_State *L)
{
    const auto &s = handle<BoundSession>(L, 1, SessionName);
    lua_createtable(L, 0, 3);
    const auto kind = s->rtc ? s->rtc->status().kind : RtcKind::Private;
    boolean(L, "mixed_audio", kind != RtcKind::Private);
    const auto unified = s->rtc && s->rtc->status().effective == GroupMode::Unified;
    boolean(L, "video_subscription", kind != RtcKind::Private && !unified);
    boolean(L, "broadcast", unified);
    boolean(L, "e2e", kind == RtcKind::Conference);
    boolean(L, "video_tx", s->rtc && s->rtc->options.video);
    boolean(L, "presentation", s->rtc && s->rtc->status().kind == RtcKind::Group && !unified);
    return 1;
}

const char *trackRole(const LocalTrack &t, const BoundSession &session)
{
    if (session.rtc && session.rtc->options.entry == Entry::Join &&
        t.track->format.kind == Kind::Video && t.track->direction == Direction::Sink && !t.remote)
        return "unified";
    if (session.rtc && session.rtc->status().effective == GroupMode::Unified)
        return t.track->format.kind == Kind::Video ? "unified" : "mixed";
    if (t.track->format.kind == Kind::Video)
        return t.screen_tx || (t.remote && t.remote->screen) ? "presentation" : "camera";
    if (t.track->direction == Direction::Source) return "microphone";
    return session.rtc && session.rtc->status().kind != RtcKind::Private ? "mixed" : "peer";
}

int trackId(lua_State *L)
{
    lua_pushinteger(L, static_cast<lua_Integer>(handle<LocalTrack>(L, 1, TrackName)->id));
    return 1;
}

int sourceAttachment(lua_State *L)
{
    auto track = handle<LocalTrack>(L, 1, TrackName);
    if (track->track->direction != Direction::Source || !track->current || track->retired) lua_pushnil(L);
    else push(L, track->current, EndpointName);
    return 1;
}

int sinkAttachment(lua_State *L)
{
    auto track = handle<LocalTrack>(L, 1, TrackName);
    if (track->track->direction != Direction::Sink || !track->current || track->retired) lua_pushnil(L);
    else push(L, track->current, EndpointName);
    return 1;
}

int trackState(lua_State *L)
{
    auto track = handle<LocalTrack>(L, 1, TrackName);
    auto attachment = track->track->endpoint();
    const auto session = track->owner.lock();
    lua_pushstring(L, track->retired || !session || session->closed() ? "closed"
        : attachment ? stateName(attachment->state()) : "idle");
    return 1;
}

int trackStats(lua_State *L)
{
    auto track = handle<LocalTrack>(L, 1, TrackName);
    if (track->current) {
        push(L, track->current, EndpointName);
        lua_replace(L, 1);
        endpointStats(L);
    } else lua_newtable(L);
    integer(L, "attachment_contention", track->track->attachmentContention());
    return 1;
}

int sessionStats(lua_State *L)
{
    const auto &s = handle<BoundSession>(L, 1, SessionName);
    pushLosses(L, sessionLosses(*s));
    integer(L, "native_bytes", s->session->budget()->used());
    integer(L, "tracks", s->tracks.size());
    integer(L, "pending_callbacks", s->running);
    if (s->rtc && s->rtc->status().effective == GroupMode::Unified) {
        const auto stats = s->rtc->broadcast()->stats();
        lua_newtable(L);
        integer(L, "requests", stats.requests);
        integer(L, "completed", stats.completed);
        integer(L, "edges", stats.edges);
        integer(L, "segments", stats.segments);
        integer(L, "not_ready", stats.not_ready);
        integer(L, "resync", stats.resync);
        integer(L, "invalid", stats.invalid);
        integer(L, "timed_out", stats.timed_out);
        integer(L, "refused", stats.refused);
        integer(L, "cancelled", stats.cancelled);
        integer(L, "bytes", stats.bytes);
        integer(L, "largest", stats.largest);
        integer(L, "mean_completion_us", stats.completed ? stats.total_us / stats.completed : 0);
        integer(L, "max_completion_us", stats.max_us);
        integer(L, "json_decode_us", stats.json_decode_us);
        integer(L, "json_decode_max_us", stats.json_decode_max_us);
        integer(L, "jobs", stats.queued);
        integer(L, "pending", stats.transport.in_flight.requests);
        integer(L, "pending_bytes", stats.transport.in_flight.bytes);
        integer(L, "peak_requests", stats.transport.peak.requests);
        integer(L, "peak_bytes", stats.transport.peak.bytes);
        integer(L, "late", stats.transport.late);
        lua_pushinteger(L, stats.first_edge_ms); lua_setfield(L, -2, "first_edge_ms");
        lua_pushinteger(L, stats.first_part_ms); lua_setfield(L, -2, "first_part_ms");
        lua_pushinteger(L, stats.last_part_ms); lua_setfield(L, -2, "last_part_ms");
        lua_setfield(L, -2, "broadcast");
    }
    if (s->rtc) if (const auto bridge = s->rtc->crypto()) {
        const auto stats = bridge->stats();
        lua_newtable(L);
        boolean(L, "available", stats.available);
        integer(L, "members", stats.members);
        integer(L, "membership_updates", stats.membership_updates);
        integer(L, "encrypt_ok", stats.encrypted);
        integer(L, "decrypt_ok", stats.decrypted);
        integer(L, "rejected", stats.rejected);
        integer(L, "timeouts", stats.timeouts);
        integer(L, "errors", stats.errors);
        integer(L, "invalidated", stats.invalidated);
        integer(L, "max_us", stats.max_us);
        integer(L, "pending", stats.transport.in_flight.requests);
        integer(L, "pending_bytes", stats.transport.in_flight.bytes);
        integer(L, "peak_requests", stats.transport.peak.requests);
        integer(L, "peak_bytes", stats.transport.peak.bytes);
        integer(L, "late", stats.transport.late);
        const auto total = stats.encrypted + stats.decrypted;
        integer(L, "mean_completion_us", total ? stats.completion_us / total : 0);
        integer(L, "mean_resume_us", total ? stats.resume_us / total : 0);
        integer(L, "dispatch_count", stats.dispatch_count);
        integer(L, "mean_dispatch_us", stats.dispatch_count ? stats.dispatch_us / stats.dispatch_count : 0);
        integer(L, "max_dispatch_us", stats.max_dispatch_us);
        const auto percentile = [&](std::uint64_t percent) {
            if (!total) return std::uint64_t(0);
            std::uint64_t sum = 0;
            for (std::size_t i = 0; i < stats.latency.size(); ++i) {
                sum += stats.latency[i];
                if (sum >= (total * percent + 99) / 100)
                    return std::min(std::uint64_t((i + 1) * 100), stats.max_us);
            }
            return stats.max_us;
        };
        integer(L, "p50_us", percentile(50));
        integer(L, "p95_us", percentile(95));
        integer(L, "p99_us", percentile(99));
        lua_setfield(L, -2, "crypto");
    }
    return 1;
}

Sender readSender(lua_State *L, int index)
{
    if (lua_isnoneornil(L, index)) return {};
    require(lua_istable(L, index), "media: expected participant identity");
    const auto kind = stringField(L, index, "kind");
    lua_getfield(L, index, "id");
    lua_Integer id = 0;
    const bool valid = tdlua_lua_integer_value(L, -1, id);
    lua_pop(L, 1);
    require(valid && ((kind == "user" && id > 0) || (kind == "chat" && id < 0)),
            "media: invalid participant identity");
    require(id > -9007199254740992LL && id < 9007199254740992LL,
            "media: participant identity exceeds TDLib int53");
    return {kind == "user" ? Sender::Kind::User : Sender::Kind::Chat, id};
}

int sessionTrack(lua_State *L)
{
    auto session = handle<BoundSession>(L, 1, SessionName);
    require(lua_istable(L, 2), "media: expected track selector table");
    if (auto owner = session->owner.lock()) owner->syncTopology(session);
    const auto kind = stringField(L, 2, "kind");
    const auto direction = stringField(L, 2, "direction");
    const auto role = stringField(L, 2, "role");
    lua_getfield(L, 2, "participant");
    const auto participant = readSender(L, lua_gettop(L));
    lua_pop(L, 1);
    std::shared_ptr<LocalTrack> match;
    if (!session->closed()) for (const auto &track : session->tracks) {
        if (!kind.empty() && kind != (track->track->format.kind == Kind::Audio ? "audio" : "video")) continue;
        if (!direction.empty() && direction != (track->track->direction == Direction::Source ? "tx" : "rx")) continue;
        if (!role.empty() && role != trackRole(*track, *session)) continue;
        if (participant.id && (!track->remote || track->remote->participant.owner != participant)) continue;
        require(!match, "media: ambiguous track selection");
        match = track;
    }
    if (match) push(L, match, TrackName);
    else lua_pushnil(L);
    return 1;
}

int subscribeTrack(lua_State *L, std::optional<VideoSubscription::Quality> quality)
{
    auto track = handle<LocalTrack>(L, 1, TrackName);
    auto session = track->owner.lock();
    auto owner = session ? session->owner.lock() : nullptr;
    require(owner && session->rtc && track->remote && !track->retired && !session->closed(),
            "media: subscription requires a live remote camera track");
    require(session->rtc->status().effective != GroupMode::Unified,
            "media: unified Broadcast video has no participant subscription");
    owner->syncTopology(session);
    require(!track->retired, "media: remote camera track retired");
    require(owner->rtc->subscription(session->rtc, track->track, quality),
            "media: subscription command not admitted");
    lua_pushboolean(L, 1);
    return 1;
}

int trackSubscribe(lua_State *L)
{
    using Quality = VideoSubscription::Quality;
    auto quality = Quality::Full;
    if (!lua_isnoneornil(L, 2)) {
        require(lua_istable(L, 2), "media: expected subscription options");
        const auto requested = stringField(L, 2, "quality");
        if (requested == "thumbnail") quality = Quality::Thumbnail;
        else if (requested == "medium") quality = Quality::Medium;
        else require(requested.empty() || requested == "full", "media: unsupported video quality");
    }
    return subscribeTrack(L, quality);
}

int trackUnsubscribe(lua_State *L) { return subscribeTrack(L, std::nullopt); }

int contextSessions(lua_State *L)
{
    auto owner = handle<LuaMedia>(L, 1, ContextName);
    lua_createtable(L, owner->sessions.size(), 0);
    int index = 0;
    for (const auto &session : owner->sessions) if (session->rtc) {
        push(L, session, SessionName);
        lua_rawseti(L, -2, ++index);
    }
    return 1;
}

int contextSession(lua_State *L)
{
    auto owner = handle<LuaMedia>(L, 1, ContextName);
    const auto *kind = lua_tostring(L, 2);
    lua_Integer id = 0;
    require(kind && tdlua_lua_integer_value(L, 3, id) && id > 0 && id <= INT32_MAX,
            "media: expected session kind and local ID");
    for (const auto &session : owner->sessions) if (session->rtc) {
        const auto status = session->rtc->status();
        if (status.id == id && std::string_view(kind) ==
                rtcKindName(status.kind)) {
            push(L, session, SessionName);
            return 1;
        }
    }
    lua_pushnil(L);
    return 1;
}

int openRtc(lua_State *L, Entry operation)
{
    auto owner = handle<LuaMedia>(L, 1, ContextName);
    require(owner->rtc && !owner->closed, "media: client RTC coordinator closed");
    int id_index = 2, opts = operation == Entry::CreateConference ? 2 : 3;
    if (operation == Entry::Attach) {
        const char *kind = lua_tostring(L, 2);
        require(kind && std::string_view(kind) == "private", "media: only pending private calls are attachable");
        id_index = 3;
        opts = 4;
    }
    lua_Integer id = 0;
    const auto max_id = operation == Entry::Call ? 9007199254740991LL : INT32_MAX;
    if (!conferenceEntry(operation))
        require(tdlua_lua_integer_value(L, id_index, id) && id > 0 && id <= max_id, "media: invalid RTC target ID");
    if (lua_isnoneornil(L, opts)) {
        lua_newtable(L);
        opts = lua_gettop(L);
    }
    require(lua_istable(L, opts), "media: expected RTC options table");
    const bool group = operation == Entry::Join || conferenceEntry(operation);
    RtcOptions config{operation, id};
    config.muted = flag(L, opts, "muted");
    bool receive_only = false;
    if (operation == Entry::Join) {
        const auto mode = stringField(L, opts, "mode");
        if (mode == "rtc") config.mode = GroupMode::Rtc;
        else if (mode == "broadcast") config.mode = GroupMode::Unified;
        else require(mode.empty() || mode == "auto", "media: expected auto, rtc or broadcast");
        lua_getfield(L, opts, "video");
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "sink");
            receive_only = !lua_isnil(L, -1);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        require(!receive_only || config.mode != GroupMode::Rtc, "media: use participant video sinks for Group RTC");
        receive_only = receive_only || config.mode == GroupMode::Unified;
        config.invite_hash = stringField(L, opts, "invite_hash");
        require(config.invite_hash.size() <= 256, "media: invite hash too long");
        lua_getfield(L, opts, "participant");
        config.sender = readSender(L, lua_gettop(L));
        lua_pop(L, 1);
    }
    if (operation == Entry::JoinConference) {
        const auto type = lua_istable(L, 2) ? stringField(L, 2, "_") : std::string{};
        if (type == "inputGroupCallMessage") {
            lua_Integer chat = 0, message = 0;
            lua_getfield(L, 2, "chat_id");
            const auto valid_chat = tdlua_lua_integer_value(L, -1, chat);
            lua_pop(L, 1);
            lua_getfield(L, 2, "message_id");
            const auto valid_message = tdlua_lua_integer_value(L, -1, message);
            lua_pop(L, 1);
            require(valid_chat && chat != 0 && chat > -9007199254740992LL && chat < 9007199254740992LL &&
                valid_message && message > 0 && message < 9007199254740992LL, "media: invalid conference message");
            config.chat_id = chat;
            config.message_id = message;
        } else {
            if (type == "inputGroupCallLink") config.invite_hash = stringField(L, 2, "link");
            else if (lua_type(L, 2) == LUA_TSTRING) {
                std::size_t size = 0;
                const char *link = lua_tolstring(L, 2, &size);
                require(size <= max_invite_link, "media: conference link too long");
                config.invite_hash.assign(link, size);
            }
            require(!config.invite_hash.empty() && config.invite_hash.size() <= max_invite_link &&
                config.invite_hash.find('\0') == std::string::npos, "media: invalid conference input");
        }
    }
    struct Spec { Kind kind; Direction direction; int index; Format format; };
    std::vector<Spec> specs;
    std::vector<const Endpoint *> prepared;
    for (const auto media_kind : {Kind::Audio, Kind::Video}) {
        const bool video = media_kind == Kind::Video;
        lua_getfield(L, opts, video ? "video" : "audio");
        const int table = lua_gettop(L);
        const bool options = lua_istable(L, table);
        require(options || lua_isnil(L, table) || (video && lua_isboolean(L, table)),
                "media: invalid audio or video options");
        if (video && !receive_only && !(options || lua_toboolean(L, table))) continue;
        if (video && !receive_only) config.video = true;
        for (auto direction : {Direction::Source, Direction::Sink}) {
            if (options) lua_getfield(L, table, direction == Direction::Source ? "source" : "sink");
            else lua_pushnil(L);
            const int endpoint_index = lua_gettop(L);
            if (receive_only && direction == Direction::Source) {
                require(lua_isnil(L, endpoint_index), "media: Broadcast RX cannot use source attachments");
                continue;
            }
            if (!receive_only && group && video && direction == Direction::Sink) {
                require(lua_isnil(L, endpoint_index), "media: attach group video sinks to participant tracks");
                continue;
            }
            auto format = video ? Format::video(640, 360, 30) : Format::audio();
            if (!lua_isnil(L, endpoint_index)) {
                const auto ep = handle<EndpointView>(L, endpoint_index, EndpointName)->endpoint;
                require(ep->options.direction == direction && ep->options.format.kind == media_kind &&
                        ep->state() == State::Idle && std::find(prepared.begin(), prepared.end(), ep.get()) == prepared.end(),
                        "media: incompatible or consumed initial attachment");
                prepared.push_back(ep.get());
                format = ep->options.format;
            }
            specs.push_back({media_kind, direction, endpoint_index, format});
        }
    }
    auto session = createEngineSession(owner);
    RtcTracks tracks;
    try {
        for (const auto &spec : specs) {
            auto track = addEngineTrack(session, spec.format, spec.direction);
            if (!lua_isnil(L, spec.index))
                attachEndpoint(L, session->tracks.back(), spec.index, spec.direction);
            auto &slot = spec.kind == Kind::Audio
                ? (spec.direction == Direction::Source ? tracks.audio_tx : tracks.audio_rx)
                : (spec.direction == Direction::Source ? tracks.video_tx : tracks.video_rx);
            slot = std::move(track);
        }
        session->rtc = std::make_shared<Participation>(std::move(config), std::move(tracks), session->session,
                                                      owner->route, session->generation);
        require(owner->rtc->open(session->rtc), "media: RTC operation was not admitted");
    } catch (...) {
        session->session->stop();
        owner->route->revoke(session->generation);
        owner->native->remove(session->session);
        std::erase(owner->sessions, session);
        throw;
    }
    pushSession(L, session);
    return 1;
}

int contextCall(lua_State *L) { return openRtc(L, Entry::Call); }
int contextAccept(lua_State *L) { return openRtc(L, Entry::Accept); }
int contextAttach(lua_State *L) { return openRtc(L, Entry::Attach); }
int contextJoin(lua_State *L) { return openRtc(L, Entry::Join); }
int contextCreateConference(lua_State *L) { return openRtc(L, Entry::CreateConference); }
int contextJoinConference(lua_State *L) { return openRtc(L, Entry::JoinConference); }
#ifdef TDLUA_TESTING
int broadcastSmoke(lua_State *L)
{
    std::size_t size = 0;
    const auto *fixture = luaL_checklstring(L, 1, &size);
    require(size <= max_stream_part, "Broadcast fixture exceeds the request budget");
    lua_pushboolean(L, broadcastFixtureSmoke(std::string(fixture, size)));
    return 1;
}

int engineSmoke(lua_State *L)
{
    lua_pushboolean(L, rtcFactorySmoke());
    Frame decoded;
    decoded.video_format = Format::video(320, 180, 30);
    decoded.bytes = decoded.video_format->unit;
    decoded.rotation = 90;
    pushInfo(L, decoded, Format::video(640, 360, 30));
    return 2;
}
int controlledSmoke(lua_State *L) { lua_pushboolean(L, rtcControlledSmoke()); return 1; }
#endif

int sessionEvent(lua_State *L, std::string_view name, int cb)
{
    auto session = handle<BoundSession>(L, 1, SessionName);
    auto owner = session->owner.lock();
    require(owner && !owner->closed, "media: client closed");
    require(name == "state" || name == "track_added" || name == "track_removed" ||
            (session->rtc && (name == "error" || name == "stats")), "media: unknown session event");
    if (cb) require(lua_isfunction(L, cb), "media: expected handler");
    // A terminal handle may schedule one fresh state snapshot per registration.
    if (std::find(owner->sessions.begin(), owner->sessions.end(), session) == owner->sessions.end()) {
        if (!cb || (name != "state" && name != "error" && name != "stats")) return 0;
        require(owner->sessions.size() < 4, "media: session notification limit");
        owner->sessions.push_back(session);
    }
    auto &slot = name == "state" ? session->state_handler :
        name == "track_added" ? session->added_handler : name == "error" ? session->error_handler :
        name == "stats" ? session->stats_handler : session->removed_handler;
    slot.replace(L, cb, owner->core.lock());
    if (name == "state") { session->seen_state.clear(); session->seen_status = UINT64_MAX; }
    if (name == "error") session->seen_error.clear();
    if (name == "stats") {
        session->seen_stats = UINT64_MAX;
        session->next_stats = {};
        for (auto &track : session->tracks) updateStatsInterest(track);
    }
    if (name == "track_added") {
        owner->syncTopology(session);
        for (auto &track : session->tracks) track->announced = false;
    }
    if (name == "track_removed" && session->rtc) {
        // A new subscription starts at the current topology, with no replay of removals.
        ++session->remove_registration;
    }
    if (name == "track_added") session->added = session->closed() ? session->tracks.size() : 0;
    if (name == "track_removed") session->removed = session->closed() ? session->tracks.size() : 0;
    owner->wake->publish();
    return 0;
}
int sessionOn(lua_State *L)
{
    const auto *event = lua_tostring(L, 2);
    require(event, "media: expected event name");
    return sessionEvent(L, event, 3);
}
int sessionOff(lua_State *L)
{
    const auto *event = lua_tostring(L, 2);
    require(event, "media: expected event name");
    return sessionEvent(L, event, 0);
}
int onState(lua_State *L) { return sessionEvent(L, "state", 2); }
int onSessionStats(lua_State *L) { return sessionEvent(L, "stats", 2); }
int onSessionError(lua_State *L) { return sessionEvent(L, "error", 2); }
int onTrackAdded(lua_State *L) { return sessionEvent(L, "track_added", 2); }
int onTrackRemoved(lua_State *L) { return sessionEvent(L, "track_removed", 2); }

#ifdef TDLUA_TESTING
int localSession(lua_State *L)
{
    auto owner = handle<LuaMedia>(L, 1, ContextName);
    push(L, owner->create(Session::Driver::LocalLoop), SessionName);
    return 1;
}

int engineSession(lua_State *L)
{
    auto session = createEngineSession(handle<LuaMedia>(L, 1, ContextName));
    addEngineTrack(session, Format::audio(), Direction::Source);
    pushSession(L, session);
    return 1;
}

int releaseGate(lua_State *L)
{
    auto *handle = static_cast<ManagedHandle *>(lua_touserdata(L, lua_upvalueindex(1)));
    auto core = handle->state->core.lock();
    lua_pushboolean(L, core && core->completeLocal(L, handle->state, 1));
    return 1;
}
int gate(lua_State *L)
{
    auto core = handle<LuaMedia>(L, 1, ContextName)->core.lock();
    require(bool(core), "media: test scheduler detached");
    auto future = core->future(true);
    pushManagedHandle(L, future, "tdlua.future");
    lua_pushvalue(L, -1);
    lua_pushcclosure(L, checkedCall<releaseGate>, 1);
    return 2;
}

struct HeldCredits { std::vector<FramePtr> leases; };
constexpr const char *HeldCreditsName = "tdlua.media.test-held-credits";
int releaseCredits(lua_State *L)
{
    auto held = handle<HeldCredits>(L, lua_upvalueindex(1), HeldCreditsName);
    held->leases.clear();
    return 0;
}
int holdCredits(lua_State *L)
{
    auto ep = handle<EndpointView>(L, 2, EndpointName)->endpoint;
    require(ep->state() == State::Active, "media: attach source before holding credit");
    auto held = std::make_shared<HeldCredits>();
    while (auto reserve = ep->reserve(ep->options.format.unit)) held->leases.push_back(std::move(reserve));
    require(!held->leases.empty(), "media: no test credit");
    push(L, held, HeldCreditsName);
    lua_pushcclosure(L, checkedCall<releaseCredits>, 1);
    return 1;
}

int smoke(lua_State *L) { lua_pushboolean(L, nativeSmoke()); return 1; }
#endif

template<class T>
void metatable(lua_State *L, const char *name, const luaL_Reg *methods)
{
    luaL_newmetatable(L, name);
    lua_pushcfunction(L, destroy<T>);
    lua_setfield(L, -2, "__gc");
    lua_newtable(L);
    luaL_setfuncs(L, methods, 0);
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);
}
}

std::shared_ptr<BoundSession> createEngineSession(const std::shared_ptr<LuaMedia> &context)
{
    return context->create(Session::Driver::Engine);
}

std::shared_ptr<Session> nativeSession(const std::shared_ptr<BoundSession> &session)
{
    return session->session;
}

std::shared_ptr<Track> addEngineTrack(const std::shared_ptr<BoundSession> &session,
                                      Format format, Direction direction)
{
    auto track = session->session->add(format, direction);
    auto handle = std::make_shared<LocalTrack>(track, session);
    handle->id = ++session->last_track;
    session->tracks.push_back(std::move(handle));
    if (auto owner = session->owner.lock()) owner->wake->publish();
    return track;
}

bool startSession(const std::shared_ptr<BoundSession> &session)
{
    if (session->closed() || !session->session->start()) return false;
    session->started = true;
    if (auto owner = session->owner.lock()) owner->wake->publish();
    return true;
}

void pushSession(lua_State *L, const std::shared_ptr<BoundSession> &session)
{
    push(L, session, SessionName);
}

void registerModule(lua_State *L)
{
    const luaL_Reg context[] = {
        {"call", checkedCall<contextCall>}, {"accept", checkedCall<contextAccept>},
        {"attach", checkedCall<contextAttach>}, {"join_video_chat", checkedCall<contextJoin>},
        {"create_conference", checkedCall<contextCreateConference>}, {"join_conference", checkedCall<contextJoinConference>},
        {"sessions", checkedCall<contextSessions>}, {"session", checkedCall<contextSession>},
#ifdef TDLUA_TESTING
        {"_local_session", checkedCall<localSession>}, {"_engine_session", checkedCall<engineSession>},
        {"_gate", checkedCall<gate>}, {"_hold_credits", checkedCall<holdCredits>},
#endif
        {nullptr, nullptr}};
    const luaL_Reg session[] = {
#ifdef TDLUA_TESTING
        {"_add_pair", checkedCall<sessionAdd>}, {"_start", checkedCall<sessionStart>},
#endif
        {"close", checkedCall<sessionStop>}, {"state", checkedCall<sessionState>},
        {"drained", checkedCall<sessionDrained>}, {"tracks", checkedCall<sessionTracks>},
        {"id", checkedCall<sessionId>}, {"kind", checkedCall<sessionKind>},
        {"ready", checkedCall<sessionReady>}, {"transport", checkedCall<sessionTransport>},
        {"start_presentation", checkedCall<sessionStartPresentation>},
        {"stop_presentation", checkedCall<sessionStopPresentation>},
        {"presentation_state", checkedCall<sessionPresentationState>},
        {"track", checkedCall<sessionTrack>}, {"capabilities", checkedCall<sessionCapabilities>},
        {"stats", checkedCall<sessionStats>}, {"set_muted", checkedCall<sessionMute>},
        {"on", checkedCall<sessionOn>}, {"off", checkedCall<sessionOff>},
        {"onState", checkedCall<onState>}, {"onTrackAdded", checkedCall<onTrackAdded>},
        {"onError", checkedCall<onSessionError>}, {"onStats", checkedCall<onSessionStats>},
        {"onTrackRemoved", checkedCall<onTrackRemoved>}, {nullptr, nullptr}};
    const luaL_Reg track[] = {{"info", checkedCall<trackFormat>}, {"format", checkedCall<trackFormat>},
        {"id", checkedCall<trackId>}, {"state", checkedCall<trackState>}, {"stats", checkedCall<trackStats>},
        {"source", checkedCall<sourceAttachment>}, {"sink", checkedCall<sinkAttachment>},
        {"subscribe", checkedCall<trackSubscribe>}, {"unsubscribe", checkedCall<trackUnsubscribe>},
        {"set_source", checkedCall<setSource>}, {"set_sink", checkedCall<setSink>},
        {"on", checkedCall<trackOn>}, {"off", checkedCall<trackOff>}, {"onState", checkedCall<trackStateOn>},
        {"onFormat", checkedCall<trackFormatOn>}, {"onError", checkedCall<trackErrorOn>},
        {"onStats", checkedCall<trackStatsOn>}, {nullptr, nullptr}};
    const luaL_Reg endpoint[] = {{"state", checkedCall<endpointState>}, {"stats", checkedCall<endpointStats>},
        {"format", checkedCall<endpointFormat>}, {"close", checkedCall<endpointClose>},
        {"on", checkedCall<endpointOn>}, {"off", checkedCall<endpointOff>}, {"onState", checkedCall<endpointStateOn>},
        {"onError", checkedCall<endpointErrorOn>}, {"onEof", checkedCall<endpointEofOn>},
        {"onStats", checkedCall<endpointStatsOn>}, {nullptr, nullptr}};
    metatable<LuaMedia>(L, ContextName, context);
    metatable<BoundSession>(L, SessionName, session);
    metatable<LocalTrack>(L, TrackName, track);
    metatable<EndpointView>(L, EndpointName, endpoint);
#ifdef TDLUA_TESTING
    const luaL_Reg held_methods[] = {{nullptr, nullptr}};
    metatable<HeldCredits>(L, HeldCreditsName, held_methods);
#endif
    lua_newtable(L);
    lua_pushcfunction(L, [](lua_State *state) {
        tdlua_lua_push_integer(state, std::chrono::duration_cast<std::chrono::microseconds>(
            Clock::now().time_since_epoch()).count());
        return 1;
    });
    lua_setfield(L, -2, "monotonic_us");
    for (int direction = 0; direction < 2; ++direction) {
        lua_newtable(L);
        for (int type = 0; type < 2; ++type) {
            lua_pushinteger(L, type);
            lua_pushinteger(L, direction);
            lua_pushcclosure(L, checkedCall<endpointNew>, 2);
            lua_setfield(L, -2, type ? "video" : "audio");
        }
        lua_setfield(L, -2, direction ? "sink" : "source");
    }
#ifdef TDLUA_TESTING
    lua_pushcfunction(L, checkedCall<smoke>);
    lua_setfield(L, -2, "_native_smoke");
    lua_pushcfunction(L, checkedCall<engineSmoke>);
    lua_setfield(L, -2, "_rtc_smoke");
    lua_pushcfunction(L, checkedCall<broadcastSmoke>);
    lua_setfield(L, -2, "_broadcast_smoke");
    lua_pushcfunction(L, checkedCall<controlledSmoke>);
    lua_setfield(L, -2, "_rtc_controlled_smoke");
#endif
    lua_setfield(L, -2, "media");
}
}
