// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "tdlua/media/rtc_types.h"
#include <bit>

namespace tdlua::media::native_rtc {
namespace api = td::td_api;

inline std::string bounded(const std::string &text, std::size_t limit = 256)
{
    return text.size() <= limit ? text : std::string{};
}

inline Sender sender(const api::MessageSender *raw)
{
    if (!raw) return {};
    if (raw->get_id() == api::messageSenderUser::ID)
        return {Sender::Kind::User, static_cast<const api::messageSenderUser &>(*raw).user_id_};
    if (raw->get_id() == api::messageSenderChat::ID)
        return {Sender::Kind::Chat, static_cast<const api::messageSenderChat &>(*raw).chat_id_};
    return {};
}

inline GroupSnapshot group(const api::groupCall &raw)
{
    return {raw.id_, raw.is_active_, raw.is_video_chat_, raw.is_live_story_, raw.is_rtmp_stream_,
        raw.is_joined_, raw.need_rejoin_, sender(raw.message_sender_id_.get())};
}

inline std::vector<SourceGroup> videoGroups(const api::groupCallParticipantVideoInfo &video)
{
    std::vector<SourceGroup> result;
    if (video.source_groups_.size() > 8) return {};
    for (const auto &group : video.source_groups_) {
        if (!group || group->semantics_.empty() || group->semantics_.size() > 16 ||
            group->source_ids_.empty() || group->source_ids_.size() > 16) {
            return {};
        }
        SourceGroup entry;
        entry.semantics = group->semantics_;
        for (auto source : group->source_ids_) {
            if (!source) {
                    return {};
            }
            entry.sources.push_back(std::uint32_t(source));
        }
        result.push_back(std::move(entry));
    }
    return result;
}

inline Participant participant(const api::groupCallParticipant &raw)
{
    Participant out;
    out.owner = sender(raw.participant_id_.get());
    out.present = !raw.order_.empty() && raw.order_ != "0";
    out.self = raw.is_current_user_;
    out.muted = raw.is_muted_for_all_users_ || raw.is_muted_for_current_user_;
    out.audio = std::uint32_t(raw.audio_source_id_);
    if (const auto &video = raw.video_info_) {
        out.camera_endpoint = bounded(video->endpoint_id_);
        out.video_paused = video->is_paused_;
        out.camera_groups = videoGroups(*video);
    }
    out.screen_audio = std::uint32_t(raw.screen_sharing_audio_source_id_);
    if (const auto &screen = raw.screen_sharing_video_info_) {
        out.screen_endpoint = bounded(screen->endpoint_id_);
        out.screen_paused = screen->is_paused_;
        out.screen_groups = videoGroups(*screen);
    }
    return out;
}

inline CallSnapshot call(const api::call &raw)
{
    CallSnapshot out;
    out.id = raw.id_;
    out.user = raw.user_id_;
    out.outgoing = raw.is_outgoing_;
    out.video = raw.is_video_;
    if (!raw.state_ || raw.state_->get_id() == api::callStatePending::ID) return out;
    if (raw.state_->get_id() == api::callStateExchangingKeys::ID) {
        out.state = CallSnapshot::State::ExchangingKeys;
        return out;
    }
    if (raw.state_->get_id() == api::callStateHangingUp::ID) {
        out.state = CallSnapshot::State::HangingUp;
        return out;
    }
    if (raw.state_->get_id() != api::callStateReady::ID) {
        out.state = CallSnapshot::State::Terminal;
        return out;
    }
    out.state = CallSnapshot::State::Ready;
    const auto &state = static_cast<const api::callStateReady &>(*raw.state_);
    out.allow_p2p = state.allow_p2p_;
    out.key = bounded(state.encryption_key_, 256);
    out.custom_parameters = bounded(state.custom_parameters_, 8192);
    if (const auto &p = state.protocol_) {
        out.protocol.min_layer = p->min_layer_;
        out.protocol.max_layer = p->max_layer_;
        if (p->library_versions_.size() <= 32)
            for (const auto &version : p->library_versions_)
                if (version.size() <= 64) out.protocol.versions.push_back(version);
    }
    if (state.servers_.size() <= 32)
        for (const auto &server : state.servers_) {
            if (!server || !server->type_) continue;
            CallServer value;
            value.id = server->id_;
            value.ipv4 = bounded(server->ip_address_);
            value.ipv6 = bounded(server->ipv6_address_);
            value.port = server->port_;
            if (server->type_->get_id() == api::callServerTypeTelegramReflector::ID) {
                const auto &info = static_cast<const api::callServerTypeTelegramReflector &>(*server->type_);
                value.reflector = true;
                value.tcp = info.is_tcp_;
                value.peer_tag = bounded(info.peer_tag_, 16);
            } else if (server->type_->get_id() == api::callServerTypeWebrtc::ID) {
                const auto &info = static_cast<const api::callServerTypeWebrtc &>(*server->type_);
                value.username = bounded(info.username_);
                value.password = bounded(info.password_);
                value.stun = info.supports_stun_;
                value.turn = info.supports_turn_;
            } else continue;
            out.servers.push_back(std::move(value));
        }
    return out;
}

inline api::object_ptr<api::Function> request(const RtcRequest &command)
{
    using Op = RtcRequest::Op;
    auto protocol = [&] {
        return api::make_object<api::callProtocol>(true, true, command.protocol.min_layer,
            command.protocol.max_layer, std::vector<std::string>(command.protocol.versions));
    };
    using api::make_object;
    switch (command.op) {
    case Op::Create: return make_object<api::createCall>(command.user, protocol(), command.video);
    case Op::Accept: return make_object<api::acceptCall>(command.call_id, protocol());
    case Op::Discard: return make_object<api::discardCall>(command.call_id, command.disconnected,
        std::string{}, command.duration, command.video, 0);
    case Op::Signal: return make_object<api::sendCallSignalingData>(command.call_id, command.payload);
    case Op::GetGroup: return make_object<api::getGroupCall>(command.call_id);
    case Op::Join: {
        api::object_ptr<api::MessageSender> as;
        if (command.sender.id) {
            if (command.sender.kind == Sender::Kind::User)
                as = make_object<api::messageSenderUser>(command.sender.id);
            else as = make_object<api::messageSenderChat>(command.sender.id);
        }
        auto params = make_object<api::groupCallJoinParameters>(
            std::bit_cast<std::int32_t>(command.audio), command.payload, command.muted, command.video);
        return make_object<api::joinVideoChat>(command.call_id, std::move(as), std::move(params), command.invite_hash);
    }
    case Op::StreamEdge: return make_object<api::getGroupCallStreams>(command.call_id);
    case Op::StreamPart: return make_object<api::getGroupCallStreamSegment>(command.call_id, command.time_offset,
        0, 1, make_object<api::groupCallVideoQualityFull>());
    case Op::GetMe: return make_object<api::getMe>();
    case Op::CreateConference:
    case Op::JoinConference: {
        auto params = make_object<api::groupCallJoinParameters>(
            std::bit_cast<std::int32_t>(command.audio), command.payload, command.muted, command.video);
        if (command.op == Op::CreateConference) return make_object<api::createGroupCall>(std::move(params));
        api::object_ptr<api::InputGroupCall> input;
        if (command.chat_id) input = make_object<api::inputGroupCallMessage>(command.chat_id, command.message_id);
        else input = make_object<api::inputGroupCallLink>(command.invite_hash);
        return make_object<api::joinGroupCall>(std::move(input), std::move(params));
    }
    case Op::Encrypt:
        return make_object<api::encryptGroupCallData>(command.call_id, make_object<api::groupCallDataChannelMain>(),
                                                       command.payload, command.prefix);
    case Op::Decrypt:
        return make_object<api::decryptGroupCallData>(command.call_id, make_object<api::messageSenderUser>(command.user),
                                                       make_object<api::groupCallDataChannelMain>(), command.payload);
    case Op::StartPresentation: return make_object<api::startGroupCallScreenSharing>(
        command.call_id, std::bit_cast<std::int32_t>(command.audio), command.payload);
    case Op::StopPresentation: return make_object<api::endGroupCallScreenSharing>(command.call_id);
    case Op::Leave: return make_object<api::leaveGroupCall>(command.call_id);
    case Op::LoadParticipants: return make_object<api::loadGroupCallParticipants>(command.call_id, 100);
    }
    throw std::invalid_argument("media: invalid signaling operation");
}

} // namespace tdlua::media::native_rtc
