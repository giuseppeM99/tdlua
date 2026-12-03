// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "tdlua/media/rtc_types.h"
#include <bit>
#include <charconv>
#include <openssl/evp.h>

namespace tdlua::media::json_rtc {
using Json = nlohmann::json;

inline const Json &field(const Json &object, const char *name)
{
    static const Json missing;
    const auto it = object.find(name);
    return it == object.end() ? missing : *it;
}

inline std::string text(const Json &object, const char *name, std::size_t limit = 256)
{
    const auto *value = field(object, name).get_ptr<const Json::string_t *>();
    if (!value || value->size() > limit) return {};
    return *value;
}

inline std::int64_t number(const Json &object, const char *name)
{
    const auto &value = field(object, name);
    if (value.is_number_unsigned()) {
        const auto n = value.get<std::uint64_t>();
        return n <= INT64_MAX ? static_cast<std::int64_t>(n) : 0;
    }
    if (value.is_number_integer()) return value.get<std::int64_t>();
    const auto *raw = value.get_ptr<const Json::string_t *>();
    if (!raw) return 0;
    std::int64_t n = 0;
    const auto end = raw->data() + raw->size();
    auto result = std::from_chars(raw->data(), end, n);
    return result.ec == std::errc{} && result.ptr == end ? n : 0;
}

inline bool flag(const Json &object, const char *name)
{
    const auto *value = field(object, name).get_ptr<const Json::boolean_t *>();
    return value && *value;
}

inline std::vector<std::int64_t> members(const Json &raw)
{
    if (!raw.is_array() || raw.size() > max_members) return {};
    std::vector<std::int64_t> result;
    for (const auto &item : raw) {
        const auto id = number(Json{{"id", item}}, "id");
        if (id <= 0) return {};
        result.push_back(id);
    }
    return result;
}

inline std::string decode(const Json &object, const char *name, std::size_t limit)
{
    auto input = text(object, name, 4 * ((limit + 2) / 3));
    if (input.empty() || input.size() % 4) return {};
    std::string output(input.size() / 4 * 3, '\0');
    int size = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(output.data()),
                               reinterpret_cast<const unsigned char *>(input.data()), int(input.size()));
    if (size < 0) return {};
    size -= (input.back() == '=') + (input[input.size() - 2] == '=');
    if (size < 0 || std::size_t(size) > limit) return {};
    output.resize(std::size_t(size));
    return output;
}

inline std::string encode(const std::string &bytes)
{
    if (bytes.empty()) return {};
    std::string output(4 * ((bytes.size() + 2) / 3) + 1, '\0');
    const int size = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(output.data()),
                                     reinterpret_cast<const unsigned char *>(bytes.data()), int(bytes.size()));
    output.resize(std::size_t(size));
    return output;
}

inline Sender sender(const Json &raw)
{
    const auto type = text(raw, "@type");
    if (type == "messageSenderUser") return {Sender::Kind::User, number(raw, "user_id")};
    if (type == "messageSenderChat") return {Sender::Kind::Chat, number(raw, "chat_id")};
    return {};
}

inline GroupSnapshot group(const Json &raw)
{
    return {int(number(raw, "id")), flag(raw, "is_active"), flag(raw, "is_video_chat"),
        flag(raw, "is_live_story"), flag(raw, "is_rtmp_stream"), flag(raw, "is_joined"),
        flag(raw, "need_rejoin"), sender(field(raw, "message_sender_id"))};
}

inline std::vector<SourceGroup> videoGroups(const Json &video)
{
    std::vector<SourceGroup> result;
    const auto &groups = field(video, "source_groups");
    if (!groups.is_array() || groups.size() > 8) return {};
    for (const auto &group : groups) {
        SourceGroup entry;
        entry.semantics = text(group, "semantics", 16);
        const auto &ids = field(group, "source_ids");
        if (entry.semantics.empty() || !ids.is_array() || ids.empty() || ids.size() > 16) {
            return {};
        }
        for (const auto &id : ids) {
            if (!id.is_number_integer()) {
                return {};
            }
            const auto value = id.get<std::int64_t>();
            if (!value || value < INT32_MIN || value > INT32_MAX) {
                return {};
            }
            entry.sources.push_back(std::uint32_t(value));
        }
        result.push_back(std::move(entry));
    }
    return result;
}

inline Participant participant(const Json &raw)
{
    Participant out;
    out.owner = sender(field(raw, "participant_id"));
    const auto order = text(raw, "order", 128);
    out.present = !order.empty() && order != "0";
    out.self = flag(raw, "is_current_user");
    out.muted = flag(raw, "is_muted_for_all_users") || flag(raw, "is_muted_for_current_user");
    out.audio = std::uint32_t(number(raw, "audio_source_id"));
    const auto &video = field(raw, "video_info");
    out.camera_endpoint = text(video, "endpoint_id");
    out.video_paused = flag(video, "is_paused");
    out.camera_groups = videoGroups(video);
    const auto &screen = field(raw, "screen_sharing_video_info");
    out.screen_audio = std::uint32_t(number(raw, "screen_sharing_audio_source_id"));
    out.screen_endpoint = text(screen, "endpoint_id");
    out.screen_paused = flag(screen, "is_paused");
    out.screen_groups = videoGroups(screen);
    return out;
}

inline CallSnapshot call(const Json &raw)
{
    CallSnapshot out;
    out.id = int(number(raw, "id"));
    out.user = number(raw, "user_id");
    out.outgoing = flag(raw, "is_outgoing");
    out.video = flag(raw, "is_video");
    const auto &state = field(raw, "state");
    const auto type = text(state, "@type");
    if (type == "callStatePending") return out;
    if (type == "callStateExchangingKeys") {
        out.state = CallSnapshot::State::ExchangingKeys;
        return out;
    }
    if (type == "callStateHangingUp") {
        out.state = CallSnapshot::State::HangingUp;
        return out;
    }
    if (type != "callStateReady") {
        out.state = CallSnapshot::State::Terminal;
        return out;
    }
    out.state = CallSnapshot::State::Ready;
    out.allow_p2p = flag(state, "allow_p2p");
    out.key = decode(state, "encryption_key", 256);
    out.custom_parameters = text(state, "custom_parameters", 8192);
    const auto &protocol = field(state, "protocol");
    out.protocol.min_layer = int(number(protocol, "min_layer"));
    out.protocol.max_layer = int(number(protocol, "max_layer"));
    const auto &versions = field(protocol, "library_versions");
    if (versions.is_array() && versions.size() <= 32)
        for (const auto &version : versions) {
            const auto *value = version.get_ptr<const Json::string_t *>();
            if (value && value->size() <= 64) out.protocol.versions.push_back(*value);
        }
    const auto &servers = field(state, "servers");
    if (servers.is_array() && servers.size() <= 32)
        for (const auto &server : servers) {
            const auto &info = field(server, "type");
            const auto kind = text(info, "@type");
            if (kind != "callServerTypeTelegramReflector" && kind != "callServerTypeWebrtc") continue;
            out.servers.push_back({number(server, "id"), text(server, "ip_address"),
                text(server, "ipv6_address"), text(info, "username"), text(info, "password"),
                decode(info, "peer_tag", 16), int(number(server, "port")),
                kind == "callServerTypeTelegramReflector", flag(info, "is_tcp"),
                flag(info, "supports_stun"), flag(info, "supports_turn")});
        }
    return out;
}

inline Json request(const RtcRequest &command)
{
    using Op = RtcRequest::Op;
    auto protocol = [&] {
        return Json{{"@type", "callProtocol"}, {"udp_p2p", true}, {"udp_reflector", true},
            {"min_layer", command.protocol.min_layer}, {"max_layer", command.protocol.max_layer},
            {"library_versions", command.protocol.versions}};
    };
    const int id = command.call_id;
    switch (command.op) {
    case Op::Create: return {{"@type", "createCall"}, {"user_id", command.user},
                             {"protocol", protocol()}, {"is_video", command.video}};
    case Op::Accept: return {{"@type", "acceptCall"}, {"call_id", id}, {"protocol", protocol()}};
    case Op::Signal: return {{"@type", "sendCallSignalingData"}, {"call_id", id}, {"data", encode(command.payload)}};
    case Op::Discard: return {{"@type", "discardCall"}, {"call_id", id}, {"is_disconnected", command.disconnected},
                              {"duration", command.duration}, {"is_video", command.video}, {"connection_id", "0"}};
    case Op::GetGroup: return {{"@type", "getGroupCall"}, {"group_call_id", id}};
    case Op::Join: {
        Json as = command.sender.kind == Sender::Kind::User
            ? Json{{"@type", "messageSenderUser"}, {"user_id", command.sender.id}}
            : Json{{"@type", "messageSenderChat"}, {"chat_id", command.sender.id}};
        if (!command.sender.id) as = nullptr;
        return {{"@type", "joinVideoChat"}, {"group_call_id", id}, {"participant_id", as},
            {"join_parameters", {{"@type", "groupCallJoinParameters"},
                {"audio_source_id", std::bit_cast<std::int32_t>(command.audio)}, {"payload", command.payload},
                {"is_muted", command.muted}, {"is_my_video_enabled", command.video}}},
            {"invite_hash", command.invite_hash}};
    }
    case Op::StreamEdge: return {{"@type", "getGroupCallStreams"}, {"group_call_id", id}};
    case Op::StreamPart: return {{"@type", "getGroupCallStreamSegment"}, {"group_call_id", id},
        {"time_offset", command.time_offset}, {"scale", 0}, {"channel_id", 1},
        {"video_quality", {{"@type", "groupCallVideoQualityFull"}}}};
    case Op::GetMe: return {{"@type", "getMe"}};
    case Op::CreateConference:
    case Op::JoinConference: {
        Json params{{"@type", "groupCallJoinParameters"}, {"audio_source_id", std::bit_cast<std::int32_t>(command.audio)},
            {"payload", command.payload}, {"is_muted", command.muted}, {"is_my_video_enabled", command.video}};
        if (command.op == Op::CreateConference)
            return {{"@type", "createGroupCall"}, {"join_parameters", std::move(params)}};
        const Json input = command.chat_id
            ? Json{{"@type", "inputGroupCallMessage"}, {"chat_id", command.chat_id}, {"message_id", command.message_id}}
            : Json{{"@type", "inputGroupCallLink"}, {"link", command.invite_hash}};
        return {{"@type", "joinGroupCall"}, {"input_group_call", input}, {"join_parameters", std::move(params)}};
    }
    case Op::Encrypt:
    case Op::Decrypt: {
        const bool encrypt = command.op == Op::Encrypt;
        Json result{{"@type", encrypt ? "encryptGroupCallData" : "decryptGroupCallData"}, {"group_call_id", id},
            {"data_channel", {{"@type", "groupCallDataChannelMain"}}}, {"data", encode(command.payload)}};
        if (encrypt) result["unencrypted_prefix_size"] = command.prefix;
        else result["participant_id"] = {{"@type", "messageSenderUser"}, {"user_id", command.user}};
        return result;
    }
    case Op::StartPresentation: return {{"@type", "startGroupCallScreenSharing"}, {"group_call_id", id},
        {"audio_source_id", std::bit_cast<std::int32_t>(command.audio)}, {"payload", command.payload}};
    case Op::StopPresentation: return {{"@type", "endGroupCallScreenSharing"}, {"group_call_id", id}};
    case Op::Leave: return {{"@type", "leaveGroupCall"}, {"group_call_id", id}};
    case Op::LoadParticipants: return {{"@type", "loadGroupCallParticipants"}, {"group_call_id", id}, {"limit", 100}};
    }
    throw std::invalid_argument("media: invalid signaling operation");
}

} // namespace tdlua::media::json_rtc
