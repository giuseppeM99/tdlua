// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "tdlua/media/rtc_controller.h"
#include <atomic>
#include <functional>
#include <memory>

struct lua_State;
namespace tdlua {
class SchedulerCore;
namespace internal { class Route; }
namespace media {
class LuaMedia;
class Session;
class Track;
struct Format;
enum class Direction;
struct BoundSession;
struct OwnerWake {
    std::shared_ptr<std::atomic<bool>> ready = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> dispatch_room{true};
    std::function<void()> ring;
    void publish() const noexcept {
        if (!ready->exchange(true) && ring) ring();
    }
    void publishRunnable() const noexcept {
        if (dispatch_room.load()) publish();
    }
};

std::shared_ptr<LuaMedia> createBinding(lua_State *L, std::shared_ptr<SchedulerCore> scheduler,
                                       std::shared_ptr<OwnerWake> wake);
internal::Route::Options rtcRouteOptions(const std::shared_ptr<LuaMedia> &context,
                                         RtcController::Send sender);
std::function<void()> nativeStop(const std::shared_ptr<LuaMedia> &context);
void bindRoute(const std::shared_ptr<LuaMedia> &context, std::shared_ptr<internal::Route> route);
int pushContext(lua_State *L, const std::shared_ptr<LuaMedia> &context);
// Coordinator calls these methods on the client owner. The returned native
// Session and Track handles can be transferred to the engine/control lane.
std::shared_ptr<BoundSession> createEngineSession(const std::shared_ptr<LuaMedia> &context);
std::shared_ptr<Session> nativeSession(const std::shared_ptr<BoundSession> &session);
std::shared_ptr<Track> addEngineTrack(const std::shared_ptr<BoundSession> &session,
                                      Format format, Direction direction);
bool startSession(const std::shared_ptr<BoundSession> &session);
void pushSession(lua_State *L, const std::shared_ptr<BoundSession> &session);
void registerModule(lua_State *L);
void prepare(const std::shared_ptr<LuaMedia> &context);
void finish(const std::shared_ptr<LuaMedia> &context) noexcept;
void closeBeforeTransport(const std::shared_ptr<LuaMedia> &context);
void close(const std::shared_ptr<LuaMedia> &context) noexcept;
}
}
