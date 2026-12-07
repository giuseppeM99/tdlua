// SPDX-License-Identifier: BSD-3-Clause
#include "tdlua/media/rtc_controller.h"

#include <algorithm>
#include <set>
#include <thread>

namespace tdlua::media {
namespace in = internal;
using Op = RtcRequest::Op;

namespace {
struct UpdateAdmission {
    std::function<void()> release;
    std::weak_ptr<Participation> target;
    bool armed = false;
    ~UpdateAdmission() { if (armed) release(); }
};

bool replaceableParticipant(const Participant &participant)
{
    return (!participant.audio || participant.muted) && !participant.screen_audio &&
        participant.camera_endpoint.empty() && participant.screen_endpoint.empty();
}
}

Participation::Participation(RtcOptions config, RtcTracks tracks, std::shared_ptr<Session> session,
                             std::shared_ptr<in::Route> route, in::Route::Resource scope)
    : media(std::move(session)), options(std::move(config)), tracks_(std::move(tracks)),
      scope_(std::move(scope)), route_(std::move(route))
{
    status_.muted = options.muted;
    status_.kind = conferenceEntry(options.entry) ? RtcKind::Conference :
        options.entry == Entry::Join ? RtcKind::Group : RtcKind::Private;
    if (options.entry != Entry::Call) status_.id = int(options.target);
}

RtcStatus Participation::status() const { std::lock_guard lock(mutex_); return status_; }
std::vector<RtcRemoteTrack> Participation::remoteTracks() const
{
    std::lock_guard lock(mutex_);
    return remote_tracks_;
}

std::shared_ptr<ConferenceCrypto> Participation::crypto() const
{
    std::lock_guard lock(mutex_);
    return crypto_;
}

std::shared_ptr<BroadcastSource> Participation::broadcast() const
{
    std::lock_guard lock(mutex_);
    return broadcast_;
}

bool Participation::drained() const
{
    const auto state = status();
    auto route = route_.lock();
    bool screen_stopped;
    {
        std::lock_guard lock(mutex_);
        screen_stopped = !presentation_ || presentation_->status().engine_stopped;
    }
    const auto context = crypto();
    const auto source = broadcast();
    return (!source || source->drained()) && (!context || context->drained()) && screen_stopped && (state.phase == Phase::Closed || state.phase == Phase::Failed) &&
           state.engine_stopped && (!route || !route->hasPending(scope_)) && media->drained();
}

RtcController::RtcController(Send sender, std::function<void()> wake, Engines engines)
    : sender_(std::move(sender)), wake_(std::move(wake)), engines_(std::move(engines)) {}

#ifdef TDLUA_TESTING
std::pair<std::size_t, std::size_t> RtcController::testReservations(const Call &call)
{
    std::lock_guard lock(filter_mutex_);
    std::size_t pending = 0;
    for (const auto &entry : call->reservations_) pending += entry.second.pending;
    return {call->reservations_.size(), pending};
}
#endif

void RtcController::change(const Call &call, const std::function<void(RtcStatus &)> &write)
{
    {
        std::lock_guard lock(call->mutex_);
        write(call->status_);
        ++call->status_.serial;
    }
    wake_();
}

bool RtcController::post(const Call &call, std::function<void()> run)
{
    auto route = route_.lock();
    return route && route->post(call->scope_, std::move(run));
}

bool RtcController::open(const Call &call)
{
    {
        std::lock_guard lock(filter_mutex_);
        std::erase_if(filter_calls_, [](const auto &entry) {
            const auto existing = entry.lock();
            if (!existing) return true;
            const auto phase = existing->status().phase;
            return phase == Phase::Closed || phase == Phase::Failed;
        });
        filter_calls_.push_back(call);
    }
    const bool admitted = post(call, [self = shared_from_this(), call] {
        try { self->begin(call); }
        catch (...) { self->closeOnRoute(call, "RTC startup failed"); }
    });
    if (!admitted) {
        std::lock_guard lock(filter_mutex_);
        std::erase_if(filter_calls_, [&call](const auto &entry) { return entry.lock() == call; });
    }
    return admitted;
}

bool RtcController::acceptsUpdate(in::Update &update)
{
    if (update.kind != in::UpdateKind::GroupParticipant) return true;
    Call dropped;
    bool accept = false;
    try {
        std::lock_guard lock(filter_mutex_);
        for (const auto &entry : filter_calls_) {
            const auto call = entry.lock();
            if (!call) continue;
            const auto state = call->status();
            if (state.kind == RtcKind::Private || state.phase == Phase::Closing ||
                state.phase == Phase::Closed || state.phase == Phase::Failed) continue;
            if (state.kind == RtcKind::Conference && (!state.id || state.id == update.local_id)) return true;
            if (state.id != update.local_id || state.effective == GroupMode::Unified) continue;
            accept = true;
            if (!update.rtc) break;
            const auto &participant = update.rtc->participant;
            if (participant.self || !participant.owner.id) break;
            const Participation::ParticipantKey key{participant.owner.kind, participant.owner.id};
            auto reservation = call->reservations_.find(key);
            if (reservation == call->reservations_.end()) {
                // A departure for an identity with no active or pending
                // mapping cannot retire a native resource.
                if (!participant.present) { accept = false; break; }
                const auto limit = replaceableParticipant(participant) ? 128u : 320u;
                if (call->reservations_.size() >= limit) {
                    std::lock_guard status_lock(call->mutex_);
                    ++call->status_.topology_dropped;
                    ++call->status_.serial;
                    dropped = call;
                    accept = false;
                    break;
                }
                reservation = call->reservations_.emplace(key, Participation::ParticipantReservation{}).first;
            }
            auto admission = std::make_shared<UpdateAdmission>();
            admission->target = call;
            admission->release = [controller = weak_from_this(), participation = std::weak_ptr(call), key] {
                const auto self = controller.lock();
                const auto owner = participation.lock();
                if (!self || !owner) return;
                std::lock_guard lock(self->filter_mutex_);
                const auto found = owner->reservations_.find(key);
                if (found == owner->reservations_.end()) return;
                if (found->second.pending) --found->second.pending;
                if (!found->second.pending && !found->second.active) owner->reservations_.erase(found);
            };
            ++reservation->second.pending;
            admission->armed = true;
            update.admission = std::move(admission);
            break;
        }
    } catch (...) {
        // Without a reservation the ordered update cannot be accounted for
        // safely; do not silently admit it as an untracked participant.
        if (auto route = route_.lock()) route->close(in::LocalState::Failed);
        return false;
    }
    if (dropped) {
        try { wake_(); }
        catch (...) { if (auto route = route_.lock()) route->close(in::LocalState::Failed); }
    }
    return accept;
}

bool RtcController::rejectUpdate(const in::Update &update)
{
    if (update.kind != in::UpdateKind::GroupParticipant) return false;
    auto route = route_.lock();
    if (!route) return false;
    std::lock_guard lock(filter_mutex_);
    for (const auto &entry : filter_calls_) {
        const auto call = entry.lock();
        if (!call) continue;
        const auto state = call->status();
        if (state.id != update.local_id || state.kind == RtcKind::Private ||
            state.phase == Phase::Closing || state.phase == Phase::Closed || state.phase == Phase::Failed)
            continue;
        // A missing participant edge is not silently discarded: fail just
        // this participation and reconcile its leave on the control lane.
        if (call->topology_failure_pending_.exchange(true)) return true;
        const bool admitted = route->postAt(call->scope_, Clock::now(), [self = shared_from_this(), call] {
            self->closeOnRoute(call, "group participant update queue saturated");
        });
        if (!admitted) call->topology_failure_pending_ = false;
        return admitted;
    }
    return false;
}

bool RtcController::close(const Call &call)
{
    if (call->drained()) return true;
    return post(call, [self = shared_from_this(), call] { self->closeOnRoute(call); });
}

bool RtcController::setPrivateMute(const Call &call, bool muted)
{
    if (call->status().kind != RtcKind::Private) return false;
    return post(call, [self = shared_from_this(), call, muted] {
        if (call->closing_) return;
        if (call->engine_) call->engine_->setMuted(muted);
        self->change(call, [muted](auto &s) { s.muted = muted; });
    });
}

RtcController::Call RtcController::find(RtcKind kind, int id) const
{
    for (const auto &call : calls_) {
        const auto state = call->status();
        if (!call->settled_ && state.kind == kind && state.id == id) return call;
    }
    return {};
}

std::shared_ptr<in::Waiter> RtcController::send(const Call &call, const RtcRequest &command,
                                               std::size_t limit, Finish done)
{
    auto route = route_.lock();
    if (!route) return {};
    try {
        return sender_(route, call->scope_, command, limit,
            [self = weak_from_this(), weak = std::weak_ptr(call), done = std::move(done)](const auto &waiter) {
                if (auto controller = self.lock())
                    if (auto target = weak.lock()) done(target, waiter.outcome(), waiter.reply());
            });
    } catch (...) {
        return {};
    }
}

void RtcController::begin(const Call &call)
{
    std::erase_if(calls_, [](const auto &entry) { return entry->drained(); });
    const auto state = call->status();
    if (calls_.size() == 4 || (state.id && find(state.kind, state.id))) {
        closeOnRoute(call, "RTC participation already managed or capacity reached");
        return;
    }
    if (state.kind == RtcKind::Conference && std::any_of(calls_.begin(), calls_.end(), [](const auto &entry) {
            return entry->status().kind == RtcKind::Conference && !entry->drained();
        })) {
        closeOnRoute(call, "RTC conference participation already managed");
        return;
    }
    calls_.push_back(call);
    if (state.kind == RtcKind::Conference) {
        identifyConferenceMember(call);
    } else if (call->options.entry == Entry::Join) {
        inspectGroup(call);
    } else if (call->options.entry == Entry::Attach) {
        const auto it = known_.find(state.id);
        if (it == known_.end() || it->second.state.state != CallSnapshot::State::Pending ||
            it->second.state.video != call->options.video) {
            closeOnRoute(call, "private attach requires a matching pending TDLib call");
            return;
        }
        // Explicit attach authorizes the user to close this participation,
        // but a failed attach never compensates someone else's raw request.
        change(call, [](auto &s) { s.signaling_confirmed = true; });
    } else {
        createOrAccept(call);
    }
}

void RtcController::createOrAccept(const Call &call)
{
    const bool outgoing = call->options.entry == Entry::Call;
    const auto state = call->status();
    if (!outgoing) {
        const auto known = known_.find(state.id);
        if (known == known_.end() || known->second.state.outgoing ||
            known->second.state.state != CallSnapshot::State::Pending ||
            known->second.state.video != call->options.video) {
            closeOnRoute(call, "accept requires a matching incoming pending TDLib call");
            return;
        }
    }
    RtcRequest command{outgoing ? Op::Create : Op::Accept};
    command.user = call->options.target;
    command.call_id = state.id;
    command.video = call->options.video;
    command.protocol = engines_.protocol();
    call->opening_ = true;
    call->opening_request_ = send(call, command, 1024,
        [this, outgoing](const Call &target, auto outcome, const auto &reply) {
            target->opening_ = false;
            target->opening_request_.reset();
            const bool success = outcome == in::Outcome::Completed &&
                (outgoing ? (reply.kind == in::ReplyKind::CallId && reply.number > 0 && reply.number <= INT32_MAX)
                          : reply.kind == in::ReplyKind::Ok);
            if (!success) {
                if (outcome == in::Outcome::Ambiguous)
                    change(target, [](auto &s) { s.remote = RemoteEnd::Uncertain; });
                closeOnRoute(target, reply.kind == in::ReplyKind::Error ? reply.text : "private control request failed");
                return;
            }
            if (outgoing) {
                const auto id = int(reply.number);
                if (find(RtcKind::Private, id)) {
                    change(target, [id](auto &s) { s.id = id; s.remote = RemoteEnd::Uncertain; });
                    closeOnRoute(target, "createCall returned an already managed id");
                    return;
                }
                change(target, [id](auto &s) { s.id = id; });
            }
            target->owns_remote_ = true;
            change(target, [](auto &s) { s.signaling_confirmed = true; });
            const auto update = known_.find(target->status().id);
            if (update != known_.end() && update->second.state.state == CallSnapshot::State::Terminal)
                target->known_terminal_ = true;
            if (target->closing_) sendClose(target);
            else if (update != known_.end()) ingestPrivate(target, update->second.state);
        });
    if (!call->opening_request_) {
        call->opening_ = false;
        closeOnRoute(call, "private control request rejected locally");
    } else watchOpen(call);
}

void RtcController::watchOpen(const Call &call)
{
    auto route = route_.lock();
    if (!route) return;
    if (route->postAt(call->scope_, Clock::now() + engines_.control_timeout,
                      [this, weak = std::weak_ptr(call)] {
        if (auto target = weak.lock()) {
            if (!target->opening_request_ || target->opening_request_->outcome() != in::Outcome::Pending) return;
            change(target, [](auto &s) { s.remote = RemoteEnd::Uncertain; });
            closeOnRoute(target, "TDLib control deadline expired");
        }
    })) return;
    change(call, [](auto &s) { s.remote = RemoteEnd::Uncertain; });
    closeOnRoute(call, "RTC deadline queue unavailable");
}

void RtcController::inspectGroup(const Call &call)
{
    RtcRequest request{Op::GetGroup};
    request.call_id = call->status().id;
    const auto waiter = send(call, request, 1024, [this](const Call &target, auto outcome, const auto &reply) {
        if (target->closing_) return;
        if (outcome != in::Outcome::Completed || reply.kind != in::ReplyKind::Group || !reply.rtc) {
            closeOnRoute(target, "getGroupCall did not return the RTC chat");
            return;
        }
        const auto &group = reply.rtc->group;
        if (group.id != target->status().id || !group.active || !group.video_chat ||
            group.live_story || group.joined || group.need_rejoin) {
            closeOnRoute(target, "unsupported video chat or participation already exists");
            return;
        }
        const bool has_source = (target->tracks_.audio_tx && target->tracks_.audio_tx->endpoint()) ||
            (target->tracks_.video_tx && target->tracks_.video_tx->endpoint()) || target->options.video;
        if (group.rtmp && (target->options.mode == GroupMode::Rtc || has_source)) {
            closeOnRoute(target, "livestream participation requires Broadcast RX");
            return;
        }
        target->rtmp_ = group.rtmp;
        prepareGroupEngine(target);
    });
    if (!waiter) closeOnRoute(call, "getGroupCall rejected locally");
    else watchGroupPreparation(call, waiter);
}

void RtcController::watchGroupPreparation(const Call &call, std::shared_ptr<in::Waiter> waiter)
{
    if (auto route = route_.lock()) {
        if (route->postAt(call->scope_, Clock::now() + engines_.control_timeout,
                          [this, weak = std::weak_ptr(call), waiter] {
            if (auto target = weak.lock()) {
                if (target->closing_ || target->opening_ || target->status().signaling_confirmed) return;
                closeOnRoute(target, waiter && waiter->outcome() == in::Outcome::Pending
                    ? "TDLib RTC preparation deadline expired" : "RTC join payload deadline expired");
            }
        })) return;
    }
    closeOnRoute(call, "RTC preparation deadline queue unavailable");
}

void RtcController::identifyConferenceMember(const Call &call)
{
    const auto waiter = send(call, RtcRequest{Op::GetMe}, 0, [this](const Call &target, auto outcome, const auto &reply) {
        if (target->closing_) return;
        auto route = route_.lock();
        if (!route || outcome != in::Outcome::Completed || reply.kind != in::ReplyKind::Integer || reply.number <= 0) {
            closeOnRoute(target, "TDLib conference identity unavailable");
            return;
        }
        {
            std::lock_guard lock(target->mutex_);
            target->crypto_ = std::make_shared<ConferenceCrypto>(route, sender_, reply.number);
        }
        prepareGroupEngine(target);
    });
    if (!waiter) closeOnRoute(call, "TDLib conference identity request rejected locally");
    else watchGroupPreparation(call, waiter);
}

void RtcController::prepareGroupEngine(const Call &call)
{
    try {
        change(call, [](auto &s) { s.phase = Phase::Starting; s.engine_stopped = false; });
        if (const auto context = call->crypto()) {
            call->engine_ = engines_.conference(call->tracks_, callbacks(call), call->options.muted,
                [context](const auto &bytes, auto user, auto encrypt, auto prefix) {
                    return context->transform(bytes, user, encrypt, prefix);
                });
        } else {
            auto route = route_.lock();
            if (!route) throw std::runtime_error("missing Broadcast route");
            auto source = std::make_shared<BroadcastSource>(route, sender_, call->status().id,
                [owner = weak_from_this(), weak = std::weak_ptr(call)](bool fatal) {
                    if (auto controller = owner.lock()) if (auto session = weak.lock())
                        controller->broadcastEvent(session, fatal);
                });
            {
                std::lock_guard lock(call->mutex_);
                call->broadcast_ = source;
            }
            auto tracks = call->tracks_;
            if (call->rtmp_ || call->options.mode == GroupMode::Unified) {
                tracks.audio_tx.reset();
                tracks.video_tx.reset();
            }
            call->engine_ = engines_.group(tracks, callbacks(call),
                call->rtmp_ || call->options.mode == GroupMode::Unified || call->options.muted, std::move(source));
        }
        call->engine_->joinPayload([self = weak_from_this(), weak = std::weak_ptr(call)]
                                   (std::uint32_t audio, std::string payload) {
            if (auto owner = self.lock()) if (auto session = weak.lock()) {
                if (!session->accepts_engine_events_) return;
                if (!owner->post(session, [owner, session, audio, payload = std::move(payload)]() mutable {
                    owner->join(session, audio, std::move(payload));
                })) if (auto route = owner->route_.lock()) route->close(in::LocalState::Overflow);
            }
        });
    } catch (...) { closeOnRoute(call, "group factory failed"); }
}

void RtcController::bindConference(const Call &call, int id, std::string payload)
{
    change(call, [id](auto &s) { s.id = id; s.signaling_confirmed = true; });
    call->owns_remote_ = true;
    if (call->closing_) { sendClose(call); return; }
    if (payload.empty()) { closeOnRoute(call, "TDLib conference response has no RTC payload"); return; }
    const auto context = call->crypto();
    {
        std::lock_guard lock(conference_mutex_);
        context->bind(id);
        if (auto snapshot = memberships_.find(id); snapshot != memberships_.end()) {
            context->update(snapshot->second);
            call->observed_members_ = snapshot->second;
        }
        live_crypto_ = context;
        crypto_call_id_ = id;
    }
    RtcRequest request{Op::GetGroup};
    request.call_id = id;
    call->opening_request_ = send(call, request, 0,
        [this, payload = std::move(payload)](const Call &target, auto outcome, const auto &reply) {
            target->opening_request_.reset();
            if (target->closing_) return;
            if (outcome != in::Outcome::Completed || reply.kind != in::ReplyKind::Group || !reply.rtc) {
                closeOnRoute(target, "TDLib conference state unavailable");
                return;
            }
            const auto &group = reply.rtc->group;
            if (group.id != target->status().id || !group.active || !group.joined || group.need_rejoin ||
                group.video_chat || group.rtmp || group.live_story) {
                closeOnRoute(target, "TDLib conference membership or mode unconfirmed");
                return;
            }
            target->joined_seen_ = true;
            target->crypto()->enable();
            activateGroup(target, payload);
        });
    if (call->opening_request_) watchOpen(call);
    else closeOnRoute(call, "TDLib conference state request rejected locally");
}

void RtcController::broadcastEvent(const Call &call, bool fatal)
{
    if (call->closing_) return;
    if (fatal) closeOnRoute(call, "Broadcast TDLib subscription or segment validation failed");
    else handleEngineState(call, call->status().transport);
}

void RtcController::activateBroadcast(const Call &call)
{
    if (call->options.mode == GroupMode::Rtc || call->options.video ||
        (call->tracks_.audio_tx && call->tracks_.audio_tx->endpoint()) ||
        (call->tracks_.video_tx && call->tracks_.video_tx->endpoint())) {
        closeOnRoute(call, "Broadcast RX cannot use RTC source attachments");
        return;
    }
    if (call->tracks_.audio_tx) call->media->retire(call->tracks_.audio_tx);
    if (call->tracks_.video_tx) call->media->retire(call->tracks_.video_tx);
    auto video = call->tracks_.video_rx;
    if (!video) {
        video = call->media->add(Format::video(640, 360, 25), Direction::Sink);
        std::lock_guard lock(call->mutex_);
        call->remote_tracks_.push_back({{}, video});
    }
    if (!call->engine_->startBroadcast(video) || !call->media->start()) {
        closeOnRoute(call, "unified Broadcast startup failed");
        return;
    }
    change(call, [](auto &s) { s.effective = GroupMode::Unified; s.phase = Phase::Active; s.muted = true; });
}

void RtcController::activateGroup(const Call &call, const std::string &payload)
{
    try {
        const auto mode = call->engine_->joinMode(payload, call->rtmp_);
        change(call, [mode](auto &s) { s.negotiated = mode; });
        if (mode == GroupMode::Unified && call->status().kind == RtcKind::Group) {
            activateBroadcast(call);
            return;
        }
        if (mode != GroupMode::Rtc || call->options.mode == GroupMode::Unified || call->tracks_.video_rx) {
            closeOnRoute(call, "negotiated group transport or RX configuration unsupported");
            return;
        }
        if (!call->engine_->applyJoin(payload) || !call->media->start()) {
            closeOnRoute(call, "RTC join response could not be applied");
            return;
        }
        change(call, [](auto &s) { s.effective = GroupMode::Rtc; s.phase = Phase::Active; });
        RtcRequest list{Op::LoadParticipants};
        list.call_id = call->status().id;
        send(call, list, 1024, [](const Call &, auto, const auto &) {});
        rebuildGroup(call);
    } catch (...) { closeOnRoute(call, "RTC join activation failed"); }
}


void RtcController::join(const Call &call, std::uint32_t audio, std::string payload)
{
    if (call->closing_) return;
    if (!audio || payload.empty() || payload.size() > max_join_payload) {
        closeOnRoute(call, "invalid engine join payload");
        return;
    }
    const auto kind = call->status().kind;
    const bool conference = kind == RtcKind::Conference;
    RtcRequest request{!conference ? Op::Join :
        call->options.entry == Entry::CreateConference ? Op::CreateConference : Op::JoinConference};
    request.chat_id = call->options.chat_id;
    request.message_id = call->options.message_id;
    request.call_id = call->status().id;
    request.sender = call->options.sender;
    request.invite_hash = call->options.invite_hash;
    request.audio = audio;
    call->main_audio_ = audio;
    request.payload = std::move(payload);
    request.muted = call->options.muted || call->rtmp_ || call->options.mode == GroupMode::Unified;
    request.video = call->options.video;
    call->opening_ = true;
    call->opening_request_ = send(call, request, max_join_payload, [this, conference](const Call &target, auto outcome, const auto &reply) {
        target->opening_ = false;
        target->opening_request_.reset();
        if (conference && outcome == in::Outcome::Completed &&
            reply.kind == in::ReplyKind::GroupInfo &&
            reply.number > 0 && reply.number <= INT32_MAX) {
            bindConference(target, int(reply.number), reply.text);
            return;
        }
        if (outcome != in::Outcome::Completed || conference || reply.kind != in::ReplyKind::Text) {
            if (outcome == in::Outcome::Ambiguous || (outcome == in::Outcome::Completed && reply.kind != in::ReplyKind::Error))
                change(target, [](auto &s) { s.remote = RemoteEnd::Uncertain; });
            closeOnRoute(target, conference ? "TDLib conference join failed" :
                         reply.kind == in::ReplyKind::Error ? reply.text : "joinVideoChat failed");
            return;
        }
        target->owns_remote_ = true;
        change(target, [](auto &s) { s.signaling_confirmed = true; });
        if (target->closing_) { sendClose(target); return; }
        activateGroup(target, reply.text);
    });
    if (!call->opening_request_) {
        call->opening_ = false;
        closeOnRoute(call, "joinVideoChat rejected locally");
    } else watchOpen(call);
}

void RtcController::ingestPrivate(const Call &call, const CallSnapshot &known)
{
    if (known.state == CallSnapshot::State::Terminal) {
        closeOnRoute(call, {}, true);
        return;
    }
    if (known.state == CallSnapshot::State::HangingUp) {
        call->external_leaving_ = true;
        closeOnRoute(call);
        return;
    }
    if (call->closing_ || call->opening_ || call->engine_ || known.state != CallSnapshot::State::Ready)
        return;
    if (call->options.video != known.video ||
        (call->options.entry == Entry::Call && (!known.outgoing || known.user != call->options.target)) ||
        (call->options.entry == Entry::Accept && known.outgoing)) {
        closeOnRoute(call, "private call identity or video mode changed");
        return;
    }
    auto &cache = known_.at(known.id);
    if (cache.incomplete) {
        closeOnRoute(call, "private signaling backlog overflow");
        return;
    }
    try {
        change(call, [](auto &s) { s.phase = Phase::Starting; s.engine_stopped = false; });
        call->engine_ = engines_.private_call(known, call->tracks_, callbacks(call));
        call->engine_->setMuted(call->status().muted);
        if (!call->media->start()) throw std::runtime_error("media worker capacity");
        for (auto &data : cache.signals) call->engine_->signal(std::move(data));
        cache.signals.clear();
        cache.bytes = 0;
        cache.state.key.clear();
        change(call, [](auto &s) { s.phase = Phase::Active; });
    } catch (...) { closeOnRoute(call, "private engine startup failed"); }
}

void RtcController::ingestSignal(const Call &call, std::string data)
{
    if (call->closing_) return;
    if (data.empty()) {
        closeOnRoute(call, "invalid or oversized private signaling data");
        return;
    }
    if (call->engine_) {
        call->engine_->signal(std::move(data));
        return;
    }
    auto &cache = known_[call->status().id];
    if (cache.signals.size() == 16 || cache.bytes + data.size() > 64 * 1024) {
        cache.incomplete = true;
        closeOnRoute(call, "private signaling backlog overflow");
        return;
    }
    cache.bytes += data.size();
    cache.signals.push_back(std::move(data));
}

RtcCallbacks RtcController::callbacks(const Call &call)
{
    auto enqueue = [self = weak_from_this(), weak = std::weak_ptr(call)](auto run) {
        try {
            if (auto owner = self.lock()) if (auto target = weak.lock()) {
                if (!target->accepts_engine_events_) return;
                if (!owner->post(target, [owner, target, run = std::move(run)]() mutable { run(*owner, target); }))
                    if (auto route = owner->route_.lock()) route->close(in::LocalState::Overflow);
            }
        } catch (...) {
            if (auto owner = self.lock()) if (auto route = owner->route_.lock()) route->close(in::LocalState::Failed);
        }
    };
    return {
        [enqueue](Connection connection) {
            enqueue([connection](auto &owner, const auto &target) { owner.handleEngineState(target, connection); });
        },
        [enqueue](std::string data) {
            enqueue([data = std::move(data)](auto &owner, const auto &target) mutable {
                owner.queueSignal(target, std::move(data));
            });
        }
    };
}

void RtcController::queueSignal(const Call &call, std::string data)
{
    if (call->closing_) return;
    if (data.empty() || data.size() > max_signal) {
        closeOnRoute(call, "invalid or oversized outgoing private signaling data");
        return;
    }
    // ICE may publish many small candidates in one actor turn. Keep a
    // bounded FIFO and submit the next candidate only after TDLib answers.
    if (call->outgoing_signals_.size() == 128 ||
        call->outgoing_signal_bytes_ + data.size() > 256 * 1024) {
        closeOnRoute(call, "private signaling queue overflow");
        return;
    }
    call->outgoing_signal_bytes_ += data.size();
    call->outgoing_signals_.push_back(std::move(data));
    sendNextSignal(call);
}

void RtcController::sendNextSignal(const Call &call)
{
    if (call->closing_ || call->signaling_in_flight_ || call->outgoing_signals_.empty()) return;
    RtcRequest request{Op::Signal};
    request.call_id = call->status().id;
    request.payload = std::move(call->outgoing_signals_.front());
    call->outgoing_signals_.pop_front();
    call->outgoing_signal_bytes_ -= request.payload.size();
    call->signaling_in_flight_ = true;
    if (!send(call, request, 1024, [this](const Call &target, auto outcome, const auto &reply) {
        target->signaling_in_flight_ = false;
        if (target->closing_) return;
        if (outcome != in::Outcome::Completed || reply.kind != in::ReplyKind::Ok) {
            closeOnRoute(target, reply.kind == in::ReplyKind::Error ? reply.text : "TDLib rejected private signaling");
            return;
        }
        sendNextSignal(target);
    })) {
        call->signaling_in_flight_ = false;
        closeOnRoute(call, "private signaling send rejected locally");
    }
}

void RtcController::handleEngineState(const Call &call, Connection connection)
{
    if (call->closing_) return;
    if (connection == Connection::Connected && call->first_connected_ == Clock::time_point{})
        call->first_connected_ = Clock::now();
    const auto context = call->crypto();
    const bool unified = call->status().effective == GroupMode::Unified;
    const bool ready = connection == Connection::Connected && (!context || context->available()) &&
        (!unified || call->broadcast()->stats().segments != 0);
    change(call, [connection, ready](auto &s) {
        s.transport = connection;
        if (ready && s.phase == Phase::Active) s.was_ready = true;
    });
    if (connection == Connection::Failed) closeOnRoute(call, "RTC engine reported failure");
}

void RtcController::observeCrypto(const in::Update &update)
{
    if (!update.rtc || (update.kind != in::UpdateKind::GroupMembership &&
                        update.kind != in::UpdateKind::GroupCall)) return;
    const auto id = int(update.local_id);
    std::lock_guard lock(conference_mutex_);
    auto context = id == crypto_call_id_ ? live_crypto_.lock() : nullptr;
    if (update.kind == in::UpdateKind::GroupMembership) {
        if (!memberships_.contains(id) && memberships_.size() == 8) memberships_.erase(memberships_.begin());
        memberships_[id] = update.rtc->members;
        if (context) context->update(update.rtc->members);
        return;
    }
    const auto &group = update.rtc->group;
    if (!group.active || !group.joined || group.need_rejoin || group.video_chat || group.rtmp || group.live_story) {
        memberships_.erase(id);
        if (context) context->invalidate();
    }
}

void RtcController::removeNonMembers(const Call &call, const ConferenceCrypto::Members &members)
{
    std::erase_if(call->participants_, [&](const auto &item) {
        const auto &owner = item.second.owner;
        const auto &previous = call->observed_members_;
        return owner.kind != Sender::Kind::User ||
            (std::find(previous.begin(), previous.end(), owner.id) != previous.end() &&
             std::find(members.begin(), members.end(), owner.id) == members.end());
    });
    call->observed_members_ = members;
}

void RtcController::observe(const in::Update &update)
{
    if (!update.rtc) return;
    const auto id = int(update.local_id);
    const auto &data = *update.rtc;
    if (update.kind == in::UpdateKind::Call || update.kind == in::UpdateKind::CallSignal) {
        auto call = find(RtcKind::Private, id);
        if (!known_.contains(id) && known_.size() >= 32) {
            const auto reclaim = std::find_if(known_.begin(), known_.end(), [&](const auto &item) {
                return !find(RtcKind::Private, item.first);
            });
            if (reclaim == known_.end()) return;
            known_.erase(reclaim);
        }
        auto &cache = known_[id];
        if (update.kind == in::UpdateKind::Call) {
            if (cache.state.id && cache.state.state == CallSnapshot::State::Terminal) return;
            cache.state = data.call;
            if (call) ingestPrivate(call, cache.state);
            if (cache.state.state == CallSnapshot::State::Terminal) {
                cache.signals.clear(); cache.bytes = 0; cache.state.key.clear();
            }
        } else if (call) {
            ingestSignal(call, data.signal);
        } else if (cache.state.state != CallSnapshot::State::Terminal) {
            if (data.signal.empty() || cache.signals.size() == 16 || cache.bytes + data.signal.size() > 64 * 1024)
                cache.incomplete = true;
            else { cache.bytes += data.signal.size(); cache.signals.push_back(data.signal); }
        }
        return;
    }

    auto call = find(RtcKind::Group, id);
    if (!call) call = find(RtcKind::Conference, id);
    if (!call) return;
    if (update.kind == in::UpdateKind::GroupParticipant && update.admission &&
        std::static_pointer_cast<UpdateAdmission>(update.admission)->target.lock() != call) return;
    if (const auto context = call->crypto(); context && update.received != Clock::time_point{} &&
        update.dispatched >= update.received) {
        context->recordDispatch(std::chrono::duration_cast<std::chrono::microseconds>(
            update.dispatched - update.received).count());
    }
    if (update.kind == in::UpdateKind::GroupMembership) {
        if (const auto context = call->crypto(); context && !call->closing_) {
            removeNonMembers(call, data.members);
            if (call->owns_remote_ && call->engine_) rebuildGroup(call);
            if (call->status().transport == Connection::Connected) handleEngineState(call, Connection::Connected);
        }
        return;
    }
    if (update.kind == in::UpdateKind::GroupCall) {
        if (!data.group.active) closeOnRoute(call, {}, true);
        else if (call->owns_remote_ && call->status().kind == RtcKind::Group &&
                 (!data.group.video_chat || data.group.live_story || data.group.rtmp != call->rtmp_))
            closeOnRoute(call, "TDLib video chat transport changed; explicit participation required");
        else if (call->status().kind == RtcKind::Conference &&
                 (data.group.video_chat || data.group.rtmp || data.group.live_story))
            closeOnRoute(call, "TDLib conference mode changed");
        else if (call->owns_remote_ && data.group.need_rejoin)
            closeOnRoute(call, "TDLib requires explicit rejoin");
        else if (call->owns_remote_ && call->joined_seen_ && !data.group.joined)
            closeOnRoute(call, {}, true);
        else if (data.group.joined) call->joined_seen_ = true;
    } else if (update.kind == in::UpdateKind::GroupParticipant) {
        if (call->closing_ || call->status().effective == GroupMode::Unified) return;
        const auto &participant = data.participant;
        if (!participant.owner.id) return;
        if (participant.self) {
            call->self_ = participant;
            if (const auto &screen = call->presentation_; screen && screen->owned_) {
                if (participant.screen_audio == screen->audio_) screen->seen_remotely_ = true;
                else if (screen->seen_remotely_ && !participant.screen_audio && participant.screen_endpoint.empty())
                    finishPresentation(call, screen, {}, true);
            }
        }
        if (participant.self && call->engine_ && call->owns_remote_) {
            call->engine_->setMuted(participant.muted);
            change(call, [&](auto &s) { s.muted = participant.muted; });
        }
        const Participation::ParticipantKey key{participant.owner.kind, participant.owner.id};
        std::optional<Participation::ParticipantKey> evicted;
        bool saturated = false, rejected = false;
        if (!participant.present || participant.self) call->participants_.erase(key);
        else if (call->participants_.size() < 128 || call->participants_.contains(key))
            call->participants_[key] = participant;
        else {
            // A muted listener can retain an audio SSRC. It is replaceable
            // only while it has no active camera or presentation source.
            auto evict = !replaceableParticipant(participant) ?
                std::find_if(call->participants_.begin(), call->participants_.end(),
                    [](const auto &entry) { return replaceableParticipant(entry.second); }) :
                call->participants_.end();
            saturated = true;
            if (evict == call->participants_.end()) rejected = true;
            else {
                evicted = evict->first;
                call->participants_.erase(evict);
                call->participants_.emplace(key, participant);
            }
        }
        if (call->status().kind == RtcKind::Group) {
            std::lock_guard lock(filter_mutex_);
            if (evicted) {
                auto old = call->reservations_.find(*evicted);
                if (old != call->reservations_.end()) {
                    old->second.active = false;
                    if (!old->second.pending) call->reservations_.erase(old);
                }
            }
            auto reservation = call->reservations_.find(key);
            if (reservation != call->reservations_.end()) {
                reservation->second.active = call->participants_.contains(key);
                if (!reservation->second.active && !reservation->second.pending)
                    call->reservations_.erase(reservation);
            }
        }
        if (saturated) change(call, [](auto &status) { ++status.topology_dropped; });
        if (rejected) return;
        if (call->engine_ && call->owns_remote_) rebuildGroup(call);
    }
}

void RtcController::rebuildGroup(const Call &call)
{
    std::map<std::uint32_t, unsigned> used_sources;
    std::map<std::string, unsigned> used_endpoints;
    std::vector<Participant> present;
    const auto crypto = call->crypto();
    for (const auto &[id, p] : call->participants_) {
        if (crypto && (p.owner.kind != Sender::Kind::User || !crypto->allows(p.owner.id))) continue;
        present.push_back(p);
        for (const bool screen : {false, true}) {
            const auto v = videoMapping(p, screen);
            if (v.audio) ++used_sources[v.audio];
            if (!v.endpoint.empty()) ++used_endpoints[v.endpoint];
            std::set<std::uint32_t> sources;
            for (const auto &group : v.groups)
                sources.insert(group.sources.begin(), group.sources.end());
            for (auto source : sources) ++used_sources[source];
        }
    }
    std::vector<RtcRemoteTrack> next;
    auto old = call->remoteTracks();
    try {
        for (const auto &p : present) for (const bool screen : {false, true}) {
            if (screen && crypto) continue;
            const auto v = videoMapping(p, screen);
            if (!v.audio || used_sources[v.audio] != 1 || v.paused || v.endpoint.empty() ||
                used_endpoints[v.endpoint] != 1 || v.groups.empty()) continue;
            const auto valid = std::all_of(v.groups.begin(), v.groups.end(), [&](const auto &group) {
                return std::all_of(group.sources.begin(), group.sources.end(), [&](auto s) {
                    return s && used_sources[s] == 1;
                });
            });
            if (!valid) continue;
            auto current = std::find_if(old.begin(), old.end(), [&](const auto &entry) {
                if (entry.screen != screen || entry.participant.owner != p.owner) return false;
                const auto before = videoMapping(entry.participant, screen);
                return before.audio == v.audio && before.endpoint == v.endpoint && before.groups == v.groups;
            });
            if (current != old.end()) {
                next.push_back(std::move(*current));
                old.erase(current);
            } else {
                RtcRemoteTrack track{p, call->media->add(Format::video(640, 360, 30), Direction::Sink)};
                track.screen = screen;
                next.push_back(std::move(track));
            }
        }
        for (auto &retired : old) call->media->retire(retired.track);
        {
            std::lock_guard lock(call->mutex_);
            call->remote_tracks_ = std::move(next);
        }
        for (auto &participant : present)
            if (used_sources[participant.audio] != 1) participant.audio = 0;
        call->engine_->participants(std::move(present));
        applySubscriptions(call);
        wake_();
    } catch (...) { closeOnRoute(call, "group track reconciliation failed"); }
}

bool RtcController::subscription(const Call &call, const std::shared_ptr<Track> &track,
                                 std::optional<VideoSubscription::Quality> quality)
{
    return post(call, [self = shared_from_this(), call, track, quality] {
        if (call->closing_ || !call->engine_ || call->status().effective == GroupMode::Unified) return;
        {
            std::lock_guard lock(call->mutex_);
            auto &tracks = call->remote_tracks_;
            auto it = std::find_if(tracks.begin(), tracks.end(), [&](const auto &entry) { return entry.track == track; });
            if (it == tracks.end()) return;
            if (it->desired == quality) return;
            it->desired = quality;
        }
        try { self->applySubscriptions(call); }
        catch (...) { self->closeOnRoute(call, "group subscription failed"); }
    });
}

void RtcController::applySubscriptions(const Call &call)
{
    std::vector<VideoSubscription> wanted;
    const auto revision = ++call->subscription_revision_;
    {
        std::lock_guard lock(call->mutex_);
        for (auto &track : call->remote_tracks_) {
            track.subscription_pending = true;
            if (track.desired) wanted.push_back({track.participant, *track.desired, track.track, track.screen});
        }
    }
    call->engine_->subscribe(std::move(wanted), [owner = weak_from_this(), target = std::weak_ptr(call), revision] {
        auto controller = owner.lock();
        auto session = target.lock();
        if (!controller || !session || !session->accepts_engine_events_) return;
        auto acknowledge = [controller, session, revision] {
            if (session->closing_ || session->subscription_revision_ != revision) return;
            {
                std::lock_guard lock(session->mutex_);
                for (auto &track : session->remote_tracks_) {
                    if (track.applied != track.desired)
                        track.observation_start = track.track->observedFrames();
                    track.applied = track.desired;
                    track.applied_revision = revision;
                    track.subscription_pending = false;
                }
            }
            controller->wake_();
        };
        if (!controller->post(session, acknowledge)) {
            auto route = controller->route_.lock();
            if (route && !route->postAt(session->scope_, Clock::now(), std::move(acknowledge)))
                route->close(in::LocalState::Overflow);
        }
    });
    wake_();
}

PresentationStatus Presentation::status() const
{
    std::lock_guard lock(mutex_);
    return status_;
}

void RtcController::changePresentation(const Screen &screen,
                                       const std::function<void(PresentationStatus &)> &write)
{
    {
        std::lock_guard lock(screen->mutex_);
        write(screen->status_);
        ++screen->status_.serial;
    }
    wake_();
}

bool RtcController::startPresentation(const Call &call, const Screen &screen)
{
    return post(call, [self = shared_from_this(), call, screen] { self->beginPresentation(call, screen); });
}

bool RtcController::stopPresentation(const Call &call, const Screen &screen)
{
    return post(call, [self = shared_from_this(), call, screen] {
        if (call->presentation_ == screen) self->finishPresentation(call, screen);
    });
}

void RtcController::clearPresentationDeadline(const Screen &screen)
{
    if (!screen->deadline_) return;
    if (auto route = route_.lock()) route->revoke(screen->deadline_);
    screen->deadline_.reset();
}

void RtcController::presentationDeadline(const Call &call, const Screen &screen, const char *reason)
{
    clearPresentationDeadline(screen);
    if (auto route = route_.lock()) {
        screen->deadline_ = route->resource();
        if (route->postAt(screen->deadline_, Clock::now() + engines_.control_timeout,
                          [this, weak_call = std::weak_ptr(call), weak_screen = std::weak_ptr(screen), reason] {
            auto target = weak_call.lock();
            auto active = weak_screen.lock();
            if (target && active && target->presentation_ == active)
                finishPresentation(target, active, reason);
        })) return;
    }
    finishPresentation(call, screen, "presentation deadline unavailable");
}

void RtcController::beginPresentation(const Call &call, const Screen &screen)
{
    const auto parent = call->status();
    const auto &self = call->self_;
    if (call->closing_ || parent.kind != RtcKind::Group || parent.phase != Phase::Active || parent.effective == GroupMode::Unified ||
        parent.transport != Connection::Connected || !call->owns_remote_ ||
        !self || !self->present || !call->main_audio_ || self->audio != call->main_audio_ ||
        self->screen_audio || !self->screen_endpoint.empty()) {
        finishPresentation(call, screen, "presentation requires a connected group with a verified unused screen source");
        return;
    }
    if (call->presentation_) {
        const auto previous = call->presentation_->status();
        if ((previous.phase != Phase::Closed && previous.phase != Phase::Failed) ||
            !previous.engine_stopped || previous.uncertain ||
            call->presentation_->starting_ || call->presentation_->ending_) {
            finishPresentation(call, screen, "previous presentation is not drained");
            return;
        }
    }
    {
        std::lock_guard lock(call->mutex_);
        call->presentation_ = screen;
    }
    changePresentation(screen, [](auto &s) { s.phase = Phase::Starting; s.engine_stopped = false; });
    const auto weak_call = std::weak_ptr(call);
    const auto weak_screen = std::weak_ptr(screen);
    auto enqueue = [weak_owner = weak_from_this(), weak_call, weak_screen](auto callback) {
        auto owner = weak_owner.lock();
        auto target = weak_call.lock();
        auto active = weak_screen.lock();
        if (!owner || !target || !active || !active->accepts_events_) return;
        if (!owner->post(target, [owner, target, active, callback = std::move(callback)]() mutable {
            if (target->presentation_ == active && !active->stopping_) callback(*owner, target, active);
        })) {
            if (active->accepts_events_)
                if (auto route = owner->route_.lock()) route->close(in::LocalState::Overflow);
        }
    };
    try {
        screen->engine_ = engines_.presentation(screen->track, {[enqueue](Connection connection) {
            enqueue([connection](auto &owner, const auto &target, const auto &active) {
                if (connection == Connection::Failed) {
                    owner.finishPresentation(target, active, "presentation transport failed");
                    return;
                }
                owner.changePresentation(active, [connection](auto &s) {
                    s.transport = connection;
                    if (connection == Connection::Connected && s.signaling_confirmed) s.phase = Phase::Active;
                });
                if (connection == Connection::Connected && active->status().signaling_confirmed)
                    owner.clearPresentationDeadline(active);
            });
        }, {}});
        screen->engine_->joinPayload([enqueue](std::uint32_t audio, std::string payload) {
            enqueue([audio, payload = std::move(payload)](auto &owner, const auto &target, const auto &active) mutable {
                owner.joinPresentation(target, active, audio, std::move(payload));
            });
        });
        presentationDeadline(call, screen, "presentation payload deadline");
    } catch (...) {
        finishPresentation(call, screen, "presentation engine startup failed");
    }
}

void RtcController::joinPresentation(const Call &call, const Screen &screen, std::uint32_t audio,
                                     std::string payload)
{
    const auto &self = call->self_;
    if (screen->starting_ || screen->owned_) return;
    if (!audio || audio == call->main_audio_ || payload.empty() || payload.size() > max_join_payload ||
        !self || !self->present || self->audio != call->main_audio_ ||
        self->screen_audio || !self->screen_endpoint.empty()) {
        finishPresentation(call, screen, "presentation payload or parent identity changed");
        return;
    }
    screen->audio_ = audio;
    RtcRequest request{Op::StartPresentation};
    request.call_id = call->status().id;
    request.audio = audio;
    request.payload = std::move(payload);
    screen->starting_ = true;
    if (!send(call, request, max_join_payload, [this, screen](const Call &target, auto outcome, const auto &reply) {
        screen->starting_ = false;
        clearPresentationDeadline(screen);
        if (outcome != in::Outcome::Completed || reply.kind != in::ReplyKind::Text) {
            if (outcome == in::Outcome::Ambiguous || reply.kind == in::ReplyKind::Oversize)
                changePresentation(screen, [](auto &s) { s.uncertain = true; });
            finishPresentation(target, screen, reply.kind == in::ReplyKind::Error
                ? reply.text : "TDLib presentation start not confirmed");
            return;
        }
        screen->owned_ = true;
        changePresentation(screen, [](auto &s) { s.signaling_confirmed = true; s.uncertain = false; });
        if (screen->stopping_ || target->closing_) {
            finishPresentation(target, screen, {}, target->known_terminal_);
            return;
        }
        try {
            if (!screen->engine_->applyJoin(reply.text)) {
                finishPresentation(target, screen, "presentation response cannot activate RTC");
                return;
            }
        } catch (...) {
            finishPresentation(target, screen, "presentation response cannot activate RTC");
            return;
        }
        if (screen->status().transport == Connection::Connected)
            changePresentation(screen, [](auto &s) { s.phase = Phase::Active; });
        else presentationDeadline(target, screen, "presentation connection deadline");
    })) {
        screen->starting_ = false;
        finishPresentation(call, screen, "presentation request was not admitted");
        return;
    }
    presentationDeadline(call, screen, "presentation start deadline");
}

void RtcController::stopPresentationEngine(const Call &call, const Screen &screen)
{
    screen->accepts_events_ = false;
    call->media->retire(screen->track);
    if (!screen->engine_) {
        changePresentation(screen, [](auto &s) { s.engine_stopped = true; });
        return;
    }
    screen->stopping_engine_ = std::shared_ptr<RtcEngine>(std::move(screen->engine_));
    try {
        std::thread([screen, wake = wake_] {
            try {
                screen->stopping_engine_->stop();
                screen->stopping_engine_.reset();
                std::lock_guard lock(screen->mutex_);
                screen->status_.engine_stopped = true;
                ++screen->status_.serial;
            } catch (...) {
                std::lock_guard lock(screen->mutex_);
                screen->status_.error = "presentation engine teardown failed";
                screen->status_.uncertain = true;
                ++screen->status_.serial;
            }
            wake();
        }).detach();
    } catch (...) {
        changePresentation(screen, [](auto &s) { s.error = "presentation teardown worker unavailable"; });
    }
}

void RtcController::finishPresentation(const Call &call, const Screen &screen,
                                       std::string error, bool remote_gone)
{
    if (!screen->stopping_) {
        screen->stopping_ = true;
        changePresentation(screen, [](auto &s) { s.phase = Phase::Closing; });
        stopPresentationEngine(call, screen);
    }
    if (!error.empty()) changePresentation(screen, [&](auto &s) {
        s.error = std::move(error);
        if ((screen->starting_ || screen->ending_) && !remote_gone) s.uncertain = true;
    });
    if (remote_gone) {
        screen->owned_ = false;
        changePresentation(screen, [](auto &s) { s.uncertain = false; });
    } else if (screen->owned_ && !screen->starting_ && !screen->ending_) {
        screen->owned_ = false;
        const auto &self = call->self_;
        const bool same = self && self->present && self->audio == call->main_audio_ &&
            (self->screen_audio == screen->audio_ ||
             (!self->screen_audio && self->screen_endpoint.empty() && !screen->seen_remotely_));
        if (same) {
            RtcRequest request{Op::StopPresentation};
            request.call_id = call->status().id;
            screen->ending_ = true;
            if (send(call, request, 1024, [this, screen](const Call &target, auto outcome, const auto &reply) {
                screen->ending_ = false;
                const bool ok = outcome == in::Outcome::Completed && reply.kind == in::ReplyKind::Ok;
                changePresentation(screen, [ok](auto &s) { s.uncertain = !ok; });
                finishPresentation(target, screen, ok ? "" : "TDLib presentation stop not confirmed");
            })) {
                presentationDeadline(call, screen, "presentation stop deadline");
                return;
            }
            screen->ending_ = false;
        }
        changePresentation(screen, [](auto &s) {
            s.uncertain = true;
            s.error = "presentation stop could not confirm ownership or submit cleanup";
        });
    }
    if (!remote_gone && (screen->starting_ || screen->ending_) && !screen->status().uncertain) return;
    clearPresentationDeadline(screen);
    changePresentation(screen, [](auto &s) {
        if (s.uncertain && s.error.empty()) s.error = "presentation outcome uncertain";
        s.phase = s.error.empty() ? Phase::Closed : Phase::Failed;
    });
    if (call->closing_ && call->presentation_ == screen) sendClose(call);
}

void RtcController::stopEngine(const Call &call)
{
    call->accepts_engine_events_ = false;
    if (auto context = call->crypto()) context->invalidate();
    if (auto source = call->broadcast()) source->stop();
    call->outgoing_signals_.clear();
    call->outgoing_signal_bytes_ = 0;
    call->media->stop();
    if (!call->engine_) {
        change(call, [](auto &s) { s.engine_stopped = true; });
        return;
    }
    call->stopping_engine_ = std::shared_ptr<RtcEngine>(std::move(call->engine_));
    // The full engine may block while joining upstream workers. The actor
    // remains free to correlate signaling completions during that time.
    try {
        std::thread([call, wake = wake_] {
            try {
                call->stopping_engine_->stop();
                call->stopping_engine_.reset();
                std::lock_guard lock(call->mutex_);
                call->status_.engine_stopped = true;
                ++call->status_.serial;
            } catch (...) {
                std::lock_guard lock(call->mutex_);
                call->status_.error = "RTC engine failed to stop";
                ++call->status_.serial;
            }
            wake();
        }).detach();
    } catch (...) {
        change(call, [](auto &s) { s.error = "RTC teardown worker unavailable"; });
    }
}

void RtcController::closeOnRoute(const Call &call, std::string error, bool remote_terminal)
{
    if (call->settled_) return;
    if (remote_terminal) call->known_terminal_ = true;
    if (!call->closing_) {
        call->closing_ = true;
        change(call, [&](auto &s) {
            s.phase = Phase::Closing;
            if (call->opening_ && s.remote == RemoteEnd::None) s.remote = RemoteEnd::Pending;
            if (!error.empty()) s.error = std::move(error);
        });
        stopEngine(call);
    } else if (!error.empty()) change(call, [&](auto &s) { s.error = std::move(error); });
    if (!call->opening_) sendClose(call);
}

void RtcController::sendClose(const Call &call)
{
    if (call->settled_ || call->sent_close_) return;
    if (const auto &screen = call->presentation_) {
        if (!screen->stopping_) {
            finishPresentation(call, screen, {}, call->known_terminal_);
            return;
        }
        if ((screen->starting_ || screen->ending_) && !screen->status().uncertain && !call->known_terminal_)
            return;
    }
    const auto state = call->status();
    const auto finish = [this](const Call &target, RemoteEnd remote) {
        target->settled_ = true;
        change(target, [remote](auto &s) {
            s.remote = remote;
            s.phase = s.error.empty() ? Phase::Closed : Phase::Failed;
        });
        if (auto route = route_.lock()) route->revoke(target->scope_);
    };
    if (call->external_leaving_ && !call->known_terminal_) {
        change(call, [](auto &s) { s.remote = RemoteEnd::Pending; });
        return;
    }
    const bool attached_close = call->options.entry == Entry::Attach && state.error.empty() &&
                                state.signaling_confirmed;
    if (call->known_terminal_ || ((!call->owns_remote_ && !attached_close) || !state.id)) {
        finish(call, call->known_terminal_ ? RemoteEnd::Confirmed : state.remote);
        return;
    }
    call->sent_close_ = true;
    change(call, [](auto &s) { s.remote = RemoteEnd::Pending; s.close_reply = CloseReply::Pending; });
    RtcRequest request{state.kind == RtcKind::Private ? Op::Discard : Op::Leave};
    request.call_id = state.id;
    request.video = call->options.video;
    request.disconnected = !state.error.empty();
    if (call->first_connected_ != Clock::time_point{})
        request.duration = int(std::min<std::int64_t>(INT32_MAX,
            std::chrono::duration_cast<std::chrono::seconds>(Clock::now()-call->first_connected_).count()));
    auto waiter = send(call, request, 1024, [this, finish](const Call &target, auto outcome, const auto &reply) {
        const bool ok = outcome == in::Outcome::Completed && reply.kind == in::ReplyKind::Ok;
        change(target, [&](auto &s) {
            s.close_reply = ok ? CloseReply::Ok :
                outcome == in::Outcome::Completed && reply.kind == in::ReplyKind::Error
                    ? CloseReply::Error : CloseReply::Unknown;
        });
        finish(target, target->known_terminal_ || ok ? RemoteEnd::Confirmed : RemoteEnd::Uncertain);
    });
    if (!waiter) {
        change(call, [](auto &s) { s.close_reply = CloseReply::Unknown; });
        finish(call, RemoteEnd::Uncertain);
        return;
    }
    if (auto route = route_.lock()) {
        if (route->postAt(call->scope_, Clock::now() + engines_.control_timeout,
                          [this, weak = std::weak_ptr(call), waiter] {
            auto target = weak.lock();
            if (target && waiter->outcome() == in::Outcome::Pending)
                change(target, [](auto &s) { s.remote = RemoteEnd::Uncertain; s.close_reply = CloseReply::Unknown; });
        })) return;
    }
    change(call, [](auto &s) { s.remote = RemoteEnd::Uncertain; s.close_reply = CloseReply::Unknown; });
}

void RtcController::shutdown(in::LocalState reason)
{
    for (auto &call : calls_) {
        if (call->settled_) continue;
        if (auto &screen = call->presentation_; screen && !screen->stopping_) {
            screen->stopping_ = true;
            stopPresentationEngine(call, screen);
            changePresentation(screen, [](auto &s) {
                s.phase = Phase::Failed;
                s.uncertain = true;
                s.error = "presentation transport invalidated";
            });
        } else if (screen && (screen->starting_ || screen->ending_)) {
            changePresentation(screen, [](auto &s) {
                s.phase = Phase::Failed;
                s.uncertain = true;
                s.error = "presentation transport invalidated";
            });
        }
        if (!call->closing_) stopEngine(call);
        call->closing_ = call->settled_ = true;
        change(call, [reason](auto &s) {
            if (reason == in::LocalState::Overflow || reason == in::LocalState::Failed) {
                s.phase = Phase::Failed;
                if (s.error.empty()) s.error = reason == in::LocalState::Overflow
                    ? "native media route overflow" : "native media route failed";
            } else {
                s.phase = Phase::Closed;
            }
            s.remote = RemoteEnd::Uncertain;
            if (s.close_reply == CloseReply::Pending) s.close_reply = CloseReply::Unknown;
        });
    }
    known_.clear();
}

const char *rtcKindName(RtcKind kind)
{
    if (kind == RtcKind::Conference) return "e2e_conference";
    if (kind == RtcKind::Group) return "group_rtc";
    return "private";
}

const char *phaseName(Phase phase)
{
    switch (phase) {
    case Phase::Pending: return "pending";
    case Phase::Starting: return "starting";
    case Phase::Active: return "active";
    case Phase::Closing: return "closing";
    case Phase::Closed: return "closed";
    case Phase::Failed: return "failed";
    }
    return "failed";
}
const char *connectionName(Connection connection)
{
    switch (connection) {
    case Connection::Connecting: return "connecting";
    case Connection::Connected: return "connected";
    case Connection::Reconnecting: return "reconnecting";
    case Connection::Failed: return "failed";
    }
    return "failed";
}
const char *closeReplyName(CloseReply reply)
{
    switch (reply) {
    case CloseReply::None: return "none";
    case CloseReply::Pending: return "pending";
    case CloseReply::Ok: return "ok";
    case CloseReply::Error: return "error";
    case CloseReply::Unknown: return "unknown";
    }
    return "unknown";
}

const char *remoteEndName(RemoteEnd remote)
{
    switch (remote) {
    case RemoteEnd::None: return "none";
    case RemoteEnd::Pending: return "pending";
    case RemoteEnd::Confirmed: return "confirmed";
    case RemoteEnd::Uncertain: return "uncertain";
    }
    return "uncertain";
}
} // namespace tdlua::media
