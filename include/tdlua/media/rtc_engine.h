// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "tdlua/media/rtc_types.h"
#include <functional>
#include <memory>
#include <vector>

namespace tdlua::media {

class Track;
class BroadcastSource;

enum class GroupMode { Auto, Rtc, Unified, Unsupported };

struct RtcTracks {
    std::shared_ptr<Track> audio_tx, audio_rx, video_tx, video_rx;
};

using CryptoTransform = std::function<std::vector<std::uint8_t>(
    const std::vector<std::uint8_t> &, std::int64_t, bool, std::int32_t)>;

enum class Connection { Connecting, Connected, Reconnecting, Failed };

struct RtcCallbacks {
    std::function<void(Connection)> connection;
    std::function<void(std::string)> signal;
};

struct VideoSubscription {
    enum class Quality { Thumbnail, Medium, Full };
    Participant participant;
    Quality max_quality = Quality::Full;
    std::shared_ptr<Track> track;
    bool screen = false;
};

class RtcEngine {
public:
    virtual ~RtcEngine() = default;
    virtual void signal(std::string data) = 0;
    virtual void setMuted(bool muted) = 0;
    virtual void joinPayload(std::function<void(std::uint32_t, std::string)> reply) = 0;
    virtual bool applyJoin(std::string reply) = 0;
    virtual GroupMode joinMode(const std::string &, bool) const { return GroupMode::Rtc; }
    virtual bool startBroadcast(const std::shared_ptr<Track> &) { return false; }
    virtual void participants(std::vector<Participant> present) = 0;
    virtual void subscribe(std::vector<VideoSubscription> wanted, std::function<void()> applied = {}) = 0;
    // Called after logical invalidation, on a dedicated teardown thread.
    virtual void stop() = 0;
};

Protocol privateProtocol();
std::unique_ptr<RtcEngine> startPrivate(const CallSnapshot &call, const RtcTracks &tracks,
                                       RtcCallbacks callbacks);
std::unique_ptr<RtcEngine> prepareGroup(const RtcTracks &tracks, RtcCallbacks callbacks, bool muted,
                                         std::shared_ptr<BroadcastSource> broadcast = {});
std::unique_ptr<RtcEngine> prepareConference(const RtcTracks &tracks, RtcCallbacks callbacks, bool muted,
                                             CryptoTransform crypto);
std::unique_ptr<RtcEngine> preparePresentation(const std::shared_ptr<Track> &track, RtcCallbacks callbacks);
bool rtcFactorySmoke();

} // namespace tdlua::media
