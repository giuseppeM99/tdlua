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
#include <utility>

namespace tdlua::media {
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
    lua_createtable(L, 0, 9);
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

struct EndpointView {
    explicit EndpointView(std::shared_ptr<Endpoint> endpoint) : endpoint(std::move(endpoint)) {}
    const std::shared_ptr<Endpoint> endpoint;
    std::weak_ptr<BoundSession> owner;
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
    OwnerRef state_handler, error_handler, format_handler;
    std::string seen_state;
    bool seen_error = false, seen_format = false;
};

}

struct BoundSession {
    const std::shared_ptr<Session> session;
    const std::weak_ptr<LuaMedia> owner;
    const internal::Route::Resource generation;
    std::vector<std::shared_ptr<LocalTrack>> tracks;
    std::atomic<bool> closing{false};
    bool started = false;
    bool closed() const { return closing || session->stopping(); }
    bool drained() const { return session->drained() && running == 0; }
    unsigned running = 0;
    OwnerRef state_handler, added_handler, removed_handler;
    std::string seen_state;
    std::size_t added = 0, removed = 0;
    ~BoundSession() { session->stop(); }
};

namespace {
struct Task {
    std::shared_ptr<Endpoint> endpoint;
    std::shared_ptr<BoundSession> session;
    ManagedStatePtr state;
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
        if (closed || !route || sessions.size() == 4)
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
    std::vector<std::shared_ptr<BoundSession>> sessions;
    std::vector<Task> tasks;
    std::vector<std::weak_ptr<EndpointView>> endpoints;
    bool closed = false, preparing = false;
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

void pushInfo(lua_State *L, const Frame &frame, const Format &fmt)
{
    lua_createtable(L, 0, 6);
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
    FramePtr input;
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
        tasks.push_back({ep, session, args.task});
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
                        auto frame = ep.reserve(length);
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
    tasks.push_back({{}, session, data.task});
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

void LuaMedia::notifyTrack(const std::shared_ptr<BoundSession> &session,
                           const std::shared_ptr<LocalTrack> &track)
{
    auto ep = track->track->endpoint();
    const auto *state = session->closed() ? "closed" : ep ? stateName(ep->state()) : "idle";
    if (track->state_handler.valid() && track->seen_state != state &&
        notice(session, track->state_handler, [state](lua_State *L) { lua_pushstring(L, state); }))
        track->seen_state = state;
    if (track->format_handler.valid() && !track->seen_format &&
        notice(session, track->format_handler, [&](lua_State *L) { pushFormat(L, track->track->format); }))
        track->seen_format = true;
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

void LuaMedia::retire(const std::shared_ptr<BoundSession> &value)
{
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
            if (session->closed() && !session->closing) retire(session);
            notify(session);
            for (const auto &track : session->tracks) notifyTrack(session, track);
            if (session->closed()) {
                const bool notice = (session->removed_handler.valid() &&
                    session->removed < session->tracks.size()) || (session->added_handler.valid() &&
                    session->added < session->tracks.size());
                if (notice && tasks.size() < tasks.capacity()) wake->publish();
                if (session->drained() && !notice) {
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
        for (const auto &track : session->tracks) {
            track->callback.reset();
            track->state_handler.reset();
            track->error_handler.reset();
            track->format_handler.reset();
        }
        session->state_handler.reset();
        session->added_handler.reset();
        session->removed_handler.reset();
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
void bindRoute(const std::shared_ptr<LuaMedia> &context, std::shared_ptr<internal::Route> route)
{ context->route = std::move(route); }
void prepare(const std::shared_ptr<LuaMedia> &context) { if (context) context->prepare(); }
void finish(const std::shared_ptr<LuaMedia> &context) noexcept { if (context && !context->closed) context->finish(); }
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
    options.format = format(L, -1, kind);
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

int trackFormat(lua_State *L)
{
    auto &track = *handle<LocalTrack>(L, 1, TrackName);
    pushFormat(L, track.track->format);
    text(L, "direction", track.track->direction == Direction::Source ? "tx" : "rx");
    return 1;
}

int trackAttach(lua_State *L, Direction direction)
{
    auto track = handle<LocalTrack>(L, 1, TrackName);
    auto owner = track->owner.lock();
    require(owner && !owner->closed() && track->track->direction == direction,
            "media: attachment direction mismatch or session closed");
    std::shared_ptr<Endpoint> ep;
    std::shared_ptr<EndpointView> view;
    std::shared_ptr<OwnerRef> callback;
    OwnerRef state_cb, error_cb, eof_cb, stats_cb;
    auto ctx = owner->owner.lock();
    require(ctx && !ctx->closed, "media: client closed");
    if (!lua_isnoneornil(L, 2)) {
        view = handle<EndpointView>(L, 2, EndpointName);
        ep = view->endpoint;
        std::erase_if(ctx->endpoints, [](const auto &item) { return item.expired(); });
        require(ctx->endpoints.size() < 128, "media: endpoint observation limit");
        ctx->endpoints.reserve(ctx->endpoints.size() + 1);
        tdlua_lua_get_value_uservalue(L, 2);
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
        view->state_handler = std::move(state_cb);
        view->error_handler = std::move(error_cb);
        view->eof_handler = std::move(eof_cb);
        view->stats_handler = std::move(stats_cb);
        ctx->endpoints.emplace_back(view);
        ep->observeState(true);
    }
    ctx->wake->publish();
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
        view->endpoint->observeStats(cb != 0);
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
    require(event == "state" || event == "format" || event == "error", "media: unknown track event");
    auto session = track->owner.lock();
    auto owner = session ? session->owner.lock() : nullptr;
    require(owner && !owner->closed, "media: client closed");
    if (std::find(owner->sessions.begin(), owner->sessions.end(), session) == owner->sessions.end()) {
        if (!cb) return 0;
        require(owner->sessions.size() < 4, "media: track notification limit");
        owner->sessions.push_back(session);
    }
    auto &ref = event == "state" ? track->state_handler :
        event == "format" ? track->format_handler : track->error_handler;
    ref.replace(L, cb, owner->core.lock());
    if (event == "state") track->seen_state.clear();
    if (event == "format") track->seen_format = false;
    if (event == "error") track->seen_error = false;
    owner->wake->publish();
    return 0;
}
int trackOn(lua_State *L) { const char *p = lua_tostring(L, 2); return trackEvent(L, p ? p : "", 3); }
int trackOff(lua_State *L) { const char *p = lua_tostring(L, 2); return trackEvent(L, p ? p : "", 0); }
int trackStateOn(lua_State *L) { return trackEvent(L, "state", 2); }
int trackFormatOn(lua_State *L) { return trackEvent(L, "format", 2); }
int trackErrorOn(lua_State *L) { return trackEvent(L, "error", 2); }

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
    require(startSession(handle<BoundSession>(L, 1, SessionName)), "media: cannot start session");
    lua_pushboolean(L, 1);
    return 1;
}

int sessionStop(lua_State *L)
{
    auto session = handle<BoundSession>(L, 1, SessionName);
    if (auto owner = session->owner.lock()) owner->retire(session);
    else session->session->stop();
    return 0;
}

int sessionState(lua_State *L)
{
    lua_pushstring(L, localState(*handle<BoundSession>(L, 1, SessionName)));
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
    const auto &session = *handle<BoundSession>(L, 1, SessionName);
    lua_createtable(L, session.closed() ? 0 : session.tracks.size(), 0);
    if (!session.closed()) {
        int index = 0;
        for (const auto &track : session.tracks) { push(L, track, TrackName); lua_rawseti(L, -2, ++index); }
    }
    return 1;
}

int sessionEvent(lua_State *L, std::string_view name, int cb)
{
    auto session = handle<BoundSession>(L, 1, SessionName);
    auto owner = session->owner.lock();
    require(owner && !owner->closed, "media: client closed");
    require(name == "state" || name == "track_added" || name == "track_removed",
            "media: unknown session event");
    if (cb) require(lua_isfunction(L, cb), "media: expected handler");
    // A terminal handle may schedule one fresh state snapshot per registration.
    if (std::find(owner->sessions.begin(), owner->sessions.end(), session) == owner->sessions.end()) {
        if (!cb || name != "state") return 0;
        require(owner->sessions.size() < 4, "media: session notification limit");
        owner->sessions.push_back(session);
    }
    auto &slot = name == "state" ? session->state_handler :
        name == "track_added" ? session->added_handler : session->removed_handler;
    slot.replace(L, cb, owner->core.lock());
    if (name == "state") session->seen_state.clear();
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
    session->tracks.push_back(std::make_shared<LocalTrack>(track, session));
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
#ifdef TDLUA_TESTING
        {"_local_session", checkedCall<localSession>}, {"_engine_session", checkedCall<engineSession>},
        {"_gate", checkedCall<gate>},
#endif
        {nullptr, nullptr}};
    const luaL_Reg session[] = {
        {"_add_pair", checkedCall<sessionAdd>}, {"_start", checkedCall<sessionStart>},
        {"close", checkedCall<sessionStop>}, {"state", checkedCall<sessionState>},
        {"drained", checkedCall<sessionDrained>}, {"tracks", checkedCall<sessionTracks>},
        {"on", checkedCall<sessionOn>}, {"off", checkedCall<sessionOff>},
        {"onState", checkedCall<onState>}, {"onTrackAdded", checkedCall<onTrackAdded>},
        {"onTrackRemoved", checkedCall<onTrackRemoved>}, {nullptr, nullptr}};
    const luaL_Reg track[] = {{"info", checkedCall<trackFormat>},
        {"set_source", checkedCall<setSource>}, {"set_sink", checkedCall<setSink>},
        {"on", checkedCall<trackOn>}, {"off", checkedCall<trackOff>}, {"onState", checkedCall<trackStateOn>},
        {"onFormat", checkedCall<trackFormatOn>}, {"onError", checkedCall<trackErrorOn>}, {nullptr, nullptr}};
    const luaL_Reg endpoint[] = {{"state", checkedCall<endpointState>}, {"stats", checkedCall<endpointStats>},
        {"format", checkedCall<endpointFormat>}, {"close", checkedCall<endpointClose>},
        {"on", checkedCall<endpointOn>}, {"off", checkedCall<endpointOff>}, {"onState", checkedCall<endpointStateOn>},
        {"onError", checkedCall<endpointErrorOn>}, {"onEof", checkedCall<endpointEofOn>},
        {"onStats", checkedCall<endpointStatsOn>}, {nullptr, nullptr}};
    metatable<LuaMedia>(L, ContextName, context);
    metatable<BoundSession>(L, SessionName, session);
    metatable<LocalTrack>(L, TrackName, track);
    metatable<EndpointView>(L, EndpointName, endpoint);
    lua_newtable(L);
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
#endif
    lua_setfield(L, -2, "media");
}
}
