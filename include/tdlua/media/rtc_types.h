// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace tdlua::media {

struct Sender {
    enum class Kind { User, Chat };
    Kind kind = Kind::User;
    std::int64_t id = 0;
    bool operator==(const Sender &) const = default;
};

struct Protocol {
    int min_layer = 0;
    int max_layer = 0;
    std::vector<std::string> versions;
};

struct CallServer {
    std::int64_t id = 0;
    std::string ipv4, ipv6, username, password, peer_tag;
    int port = 0;
    bool reflector = false, tcp = false, stun = false, turn = false;
};

struct CallSnapshot {
    enum class State { Pending, ExchangingKeys, Ready, HangingUp, Terminal };
    int id = 0;
    std::int64_t user = 0;
    State state = State::Pending;
    bool outgoing = false, video = false, allow_p2p = false;
    Protocol protocol;
    std::string key, custom_parameters;
    std::vector<CallServer> servers;
};

struct GroupSnapshot {
    int id = 0;
    bool active = false, video_chat = false, live_story = false, rtmp = false,
         joined = false, need_rejoin = false;
    Sender self;
};

struct SourceGroup {
    std::string semantics;
    std::vector<std::uint32_t> sources;
    bool operator==(const SourceGroup &) const = default;
};

struct Participant {
    Sender owner;
    std::uint32_t audio = 0;
    bool present = false, self = false, video_paused = false;
    std::string camera_endpoint;
    std::vector<SourceGroup> camera_groups;
    bool muted = false;
};

struct RtcUpdate {
    CallSnapshot call;
    GroupSnapshot group;
    Participant participant;
    std::string signal;
};

// Engine parameters are marshalled only at the two TDLib transport edges.
struct RtcRequest {
    enum class Op { Create, Accept, Signal, Discard, GetGroup, Join, Leave, LoadParticipants };
    Op op;
    int call_id = 0;
    std::int64_t user = 0;
    Protocol protocol;
    bool video = false, muted = false, disconnected = false;
    Sender sender;
    std::uint32_t audio = 0;
    int duration = 0;
    std::string payload, invite_hash;
    std::size_t charge() const noexcept {
        std::size_t bytes = sizeof(*this) + payload.size() + invite_hash.size();
        for (const auto &version : protocol.versions) bytes += version.size() + sizeof(version);
        return bytes;
    }
};

inline constexpr std::size_t max_signal = 32 * 1024;
inline constexpr std::size_t max_join_payload = 48 * 1024;
} // namespace tdlua::media
