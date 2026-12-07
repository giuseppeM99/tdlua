// SPDX-License-Identifier: BSD-3-Clause
#include <future>
#include "tdlua/media/rtc_controller.h"
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace tdlua::media {
namespace {
namespace in = internal;
using namespace std::chrono_literals;
using Op = RtcRequest::Op;

void expect(bool pass, const char *why)
{
    if (!pass) throw std::runtime_error(why);
}

template<class Predicate>
void eventually(Predicate predicate, const char *why)
{
    const auto limit = Clock::now() + 2s;
    while (!predicate() && Clock::now() < limit) std::this_thread::sleep_for(1ms);
    expect(predicate(), why);
}

struct Observed {
    std::mutex mutex;
    std::vector<std::string> input;
    std::vector<Participant> participant_mapping;
    std::atomic<unsigned> created{0}, stopped{0}, subscribed{0}, subscription_calls{0};
    bool emit_payload = true;
    std::atomic<bool> defer_subscription{false};
    std::function<void()> pending_subscription;
    CryptoTransform transform;
};

class FakeRtc final : public RtcEngine {
public:
    FakeRtc(std::shared_ptr<Observed> records, RtcCallbacks callbacks, std::uint32_t audio = 77)
        : records_(std::move(records)), callbacks_(std::move(callbacks)), audio_(audio) { ++records_->created; }
    void signal(std::string data) override {
        std::lock_guard lock(records_->mutex);
        records_->input.push_back(std::move(data));
    }
    void setMuted(bool) override {}
    void joinPayload(std::function<void(std::uint32_t, std::string)> reply) override {
        if (records_->emit_payload) reply(audio_, "local-offer");
    }
    GroupMode joinMode(const std::string &reply, bool rtmp) const override {
        if (rtmp && reply == "unified-answer") return GroupMode::Unified;
        return GroupMode::Rtc;
    }
    bool startBroadcast(const std::shared_ptr<Track> &track) override {
        callbacks_.connection(Connection::Connected);
        return track && track->direction == Direction::Sink;
    }
    bool applyJoin(std::string reply) override {
        if (reply != "remote-answer") return false;
        callbacks_.connection(Connection::Connected);
        return true;
    }
    void participants(std::vector<Participant> participants) override {
        std::lock_guard lock(records_->mutex);
        records_->participant_mapping = std::move(participants);
    }
    void subscribe(std::vector<VideoSubscription> wanted, std::function<void()> completion) override {
        records_->subscribed = unsigned(wanted.size());
        ++records_->subscription_calls;
        if (!completion) return;
        if (records_->defer_subscription) {
            std::lock_guard lock(records_->mutex);
            records_->pending_subscription = std::move(completion);
        } else completion();
    }
    void stop() override { ++records_->stopped; }
private:
    std::shared_ptr<Observed> records_;
    RtcCallbacks callbacks_;
    std::uint32_t audio_;
};

struct Fixture {
    struct Sent { std::uint64_t id; RtcRequest request; };
    struct Shared {
        std::mutex mutex;
        std::deque<Sent> sent;
        std::shared_ptr<Observed> records = std::make_shared<Observed>();
        std::uint64_t sequence = 0;
    };

    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
    std::shared_ptr<RtcController> controller;
    std::shared_ptr<in::Route> route;
    explicit Fixture(std::chrono::milliseconds timeout = std::chrono::seconds(20),
                     bool emit_payload = true, unsigned signal_count = 1)
    {
        auto state = shared;
        state->records->emit_payload = emit_payload;
        auto create = [records = state->records](const RtcTracks &, RtcCallbacks callbacks) {
            return std::make_unique<FakeRtc>(records, std::move(callbacks));
        };
        RtcController::Engines engines;
        engines.control_timeout = timeout;
        engines.protocol = [] { return Protocol{65, 92, {"controlled"}}; };
        engines.private_call = [create, signal_count](const CallSnapshot &, const RtcTracks &tracks, RtcCallbacks callbacks) {
            auto result = create(tracks, callbacks);
            callbacks.connection(Connection::Connected);
            callbacks.signal("engine-signal");
            for (unsigned i = 1; i < signal_count; ++i)
                callbacks.signal("engine-signal-" + std::to_string(i));
            return result;
        };
        engines.group = [create](const RtcTracks &tracks, RtcCallbacks callbacks, bool, std::shared_ptr<BroadcastSource>) {
            return create(tracks, std::move(callbacks));
        };
        engines.conference = [create, records = state->records](const RtcTracks &tracks, RtcCallbacks callbacks,
                                                                bool, CryptoTransform transform) {
            {
                std::lock_guard lock(records->mutex);
                records->transform = std::move(transform);
            }
            return create(tracks, std::move(callbacks));
        };
        engines.presentation = [records = state->records](const std::shared_ptr<Track> &, RtcCallbacks callbacks) {
            return std::make_unique<FakeRtc>(records, std::move(callbacks), 78);
        };
        controller = std::make_shared<RtcController>(
            [state](const auto &route, const auto &scope, const auto &request, auto limit, auto done) {
                std::lock_guard lock(state->mutex);
                const auto id = ++state->sequence;
                auto waiter = route->admit(id, scope, request.broadcast() ? in::Lane::Broadcast :
                    request.crypto() ? in::Lane::Crypto : in::Lane::Control, request.charge(), limit, std::move(done));
                if (waiter) state->sent.push_back({id, request});
                return waiter;
            }, [] {}, std::move(engines));
        in::Route::Options options;
        if (signal_count > 1) options.update_capacity = 192;
        options.accepts_update = [owner = controller](auto &update) { return owner->acceptsUpdate(update); };
        options.reject_update = [owner = controller](const auto &update) { return owner->rejectUpdate(update); };
        options.invalidate_media = [owner = controller](const auto &update) { owner->observeCrypto(update); };
        options.lanes[static_cast<std::size_t>(in::Lane::Crypto)] = {12, 2 * 1024 * 1024};
        options.lanes[static_cast<std::size_t>(in::Lane::Broadcast)] = {3, 3 * (max_stream_part + 4096)};
        options.observe = [owner = controller](const auto &update) { owner->observe(update); };
        options.on_close = [owner = controller](auto reason) { owner->shutdown(reason); };
        route = std::make_shared<in::Route>(std::make_shared<in::Budget>(), std::move(options), [] {});
        controller->bind(route);
        route->start();
    }
    ~Fixture() { route->close(in::LocalState::TransportTerminal, true); }

    Sent take(Op expected)
    {
        eventually([&] { std::lock_guard lock(shared->mutex); return !shared->sent.empty(); },
                   "TDLib request did not reach controlled transport");
        std::lock_guard lock(shared->mutex);
        auto result = std::move(shared->sent.front());
        shared->sent.pop_front();
        if (result.request.op != expected)
            throw std::runtime_error("unexpected TDLib operation " + std::to_string(int(result.request.op)) +
                                     ", expected " + std::to_string(int(expected)));
        return result;
    }
    bool empty()
    {
        std::lock_guard lock(shared->mutex);
        return shared->sent.empty();
    }
    void reply(const Sent &sent, in::Reply reply)
    {
        route->settle(sent.id, in::Outcome::Completed, std::move(reply));
    }
    std::shared_ptr<Participation> open(Entry op, int id)
    {
        auto session = std::make_shared<Session>(clientBudget(), [] {});
        RtcTracks tracks{session->add(Format::audio(), Direction::Source),
                         session->add(Format::audio(), Direction::Sink), {}, {}};
        auto call = std::make_shared<Participation>(RtcOptions{op, id}, tracks, session, route, route->resource());
        expect(controller->open(call), "open admitted");
        return call;
    }
    void update(in::UpdateKind kind, int id, RtcUpdate update)
    {
        in::Update envelope;
        envelope.kind = kind;
        envelope.local_id = id;
        envelope.rtc = std::make_shared<RtcUpdate>(std::move(update));
        route->publish(std::move(envelope));
    }
    void privateState(int id, bool outgoing, CallSnapshot::State state)
    {
        RtcUpdate event;
        event.call.id = id;
        event.call.user = 22;
        event.call.outgoing = outgoing;
        event.call.state = state;
        update(in::UpdateKind::Call, id, std::move(event));
    }
    void signal(int id, std::string data)
    {
        RtcUpdate event;
        event.signal = std::move(data);
        update(in::UpdateKind::CallSignal, id, std::move(event));
    }
    void member(int owner, std::string endpoint, bool present = true, bool muted = false)
    {
        RtcUpdate update;
        update.participant = {{Sender::Kind::User, owner}, std::uint32_t(100 + owner),
            present, false, false, std::move(endpoint), {{"SIM", {std::uint32_t(200 + owner)}}}};
        update.participant.muted = muted;
        this->update(in::UpdateKind::GroupParticipant, 9, std::move(update));
    }
};

void privateOutgoing()
{
    Fixture f;
    auto call = f.open(Entry::Call, 22);
    const auto request = f.take(Op::Create);
    f.privateState(4, true, CallSnapshot::State::Pending);
    f.signal(4, "early");
    f.reply(request, {in::ReplyKind::CallId, 4});
    eventually([&] { return call->status().signaling_confirmed; }, "create completion");
    expect(call->status().phase == Phase::Pending && f.shared->records->created == 0,
           "pending/ringing must not start the engine");
    f.privateState(4, true, CallSnapshot::State::Ready);
    const auto emitted = f.take(Op::Signal);
    expect(emitted.request.payload == "engine-signal", "outgoing signaling");
    f.reply(emitted, {in::ReplyKind::Ok});
    eventually([&] { return call->status().was_ready; }, "engine readiness");
    {
        std::lock_guard lock(f.shared->records->mutex);
        expect(f.shared->records->input == std::vector<std::string>{"early"}, "early signal routed once");
    }
    f.privateState(4, true, CallSnapshot::State::HangingUp);
    eventually([&] { return call->status().remote == RemoteEnd::Pending; }, "controlled raw hangup");
    expect(!call->drained() && f.empty(), "hanging up is neither remote confirmation nor a duplicate discard");
    f.privateState(4, true, CallSnapshot::State::Terminal);
    f.signal(4, "late");
    eventually([&] { return call->drained(); }, "remote terminal and engine drain");
    expect(f.empty(), "remote terminal never triggers redundant discard");

    auto next = f.open(Entry::Call, 22);
    const auto late = f.take(Op::Create);
    expect(f.controller->close(next), "concurrent close before create completion");
    f.reply(late, {in::ReplyKind::CallId, 5});
    const auto discard = f.take(Op::Discard);
    expect(discard.request.call_id == 5, "compensate only owned late create");
    f.reply(discard, {in::ReplyKind::Ok});
    eventually([&] { return next->drained(); }, "late create compensation drained");
    expect(f.shared->records->created == 1, "cancelled create did not start engine");
}

void privateSignalingBurst()
{
    Fixture f(20s, true, 40);
    auto call = f.open(Entry::Call, 22);
    f.reply(f.take(Op::Create), {in::ReplyKind::CallId, 14});
    f.privateState(14, true, CallSnapshot::State::Ready);
    auto sent = f.take(Op::Signal);
    expect(sent.request.payload == "engine-signal", "first signal stays first");
    auto fence = std::make_shared<std::atomic<bool>>(false);
    expect(f.route->post(f.route->resource(), [fence] { fence->store(true); }), "actor fence");
    eventually([&] { return fence->load(); }, "burst queued");
    expect(f.empty(), "exactly one in-flight request after burst");
    for (unsigned i = 1; i < 40; ++i) {
        f.reply(sent, {in::ReplyKind::Ok});
        sent = f.take(Op::Signal);
        expect(sent.request.payload == "engine-signal-" + std::to_string(i), "queued signaling stays ordered");
    }
    f.reply(sent, {in::ReplyKind::Ok});
    f.privateState(14, true, CallSnapshot::State::Terminal);
    eventually([&] { return call->drained(); }, "signaling and engine drain");
    expect(f.empty(), "no extra send after drain");
}

void privateIncoming()
{
    Fixture f;
    f.privateState(6, false, CallSnapshot::State::Pending);
    auto attached = f.open(Entry::Attach, 6);
    eventually([&] { return attached->status().signaling_confirmed; }, "raw call attaches before accept");
    expect(f.empty() && f.shared->records->created == 0, "attach has no network side effect");
    f.privateState(6, false, CallSnapshot::State::Terminal);
    eventually([&] { return attached->drained(); }, "reject before ready");
    f.privateState(7, false, CallSnapshot::State::Pending);
    auto accepted = f.open(Entry::Accept, 7);
    const auto accept = f.take(Op::Accept);
    f.privateState(7, false, CallSnapshot::State::Ready);
    f.reply(accept, {in::ReplyKind::Ok});
    f.reply(f.take(Op::Signal), {in::ReplyKind::Ok});
    eventually([&] { return accepted->status().was_ready; }, "accept correlates earlier ready update");
    expect(f.controller->close(accepted), "local close posted");
    expect(f.controller->close(accepted), "repeated close posted");
    f.reply(f.take(Op::Discard), {in::ReplyKind::Ok});
    eventually([&] { return accepted->drained(); }, "local close drained");
    expect(f.empty(), "one discard after repeated close");
}

void timedCreate()
{
    Fixture f(30ms);
    auto call = f.open(Entry::Call, 22);
    const auto request = f.take(Op::Create);
    eventually([&] { return call->status().remote == RemoteEnd::Uncertain; },
               "native deadline changes local state");
    expect(!call->drained() && f.route->status().in_flight.requests == 1,
           "expired deadline retains transport credit");
    f.reply(request, {in::ReplyKind::CallId, 15});
    const auto discard = f.take(Op::Discard);
    expect(discard.request.call_id == 15, "late owned call is compensated after deadline");
    f.reply(discard, {in::ReplyKind::Ok});
    eventually([&] { return call->drained(); }, "deadline reconciliation drains");
    expect(call->status().remote == RemoteEnd::Confirmed && f.shared->records->created == 0,
           "late timed-out create cleaned exactly once");
}

void timedGroupPreparation()
{
    Fixture f(60ms, false);
    auto reading = f.open(Entry::Join, 9);
    const auto request = f.take(Op::GetGroup);
    eventually([&] { return reading->status().phase == Phase::Failed; }, "group state deadline");
    expect(!reading->drained() && f.route->status().in_flight.requests == 1,
           "expired group state request still holds transport credit");
    auto group_info = std::make_shared<RtcUpdate>();
    group_info->group = {9, true, true, false, false, false, false, {}};
    f.reply(request, {in::ReplyKind::Group, 0, {}, group_info});
    eventually([&] { return reading->drained(); }, "late group state settles after invalidation");
    expect(f.empty() && f.shared->records->created == 0, "late group state cannot start transport");
    auto preparing = f.open(Entry::Join, 9);
    f.reply(f.take(Op::GetGroup), {in::ReplyKind::Group, 0, {}, group_info});
    eventually([&] { return preparing->drained(); }, "engine without payload stops");
    expect(preparing->status().error == "RTC join payload deadline expired" &&
           f.shared->records->created == 1 && f.shared->records->stopped == 1 && f.empty(),
           "missing offer never issues join or leave");
}

void pendingReservationDuringOpeningAndClose()
{
    Fixture f;
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto gate = release->get_future().share();
    expect(f.route->post(f.route->resource(), [entered, gate] { entered->set_value(); gate.wait(); }),
           "opening blocker admitted");
    expect(entered->get_future().wait_for(2s) == std::future_status::ready, "opening blocker started");
    auto group = f.open(Entry::Join, 9);
    in::Update update;
    update.kind = in::UpdateKind::GroupParticipant;
    update.local_id = 9;
    auto data = std::make_shared<RtcUpdate>();
    data->participant.owner.id = 42;
    data->participant.audio = 142;
    data->participant.muted = true;
    data->participant.present = true;
    update.rtc = data;
    expect(f.controller->acceptsUpdate(update), "opening update reserved");
    expect(f.controller->testReservations(group) == std::make_pair(std::size_t(1), std::size_t(1)),
           "opening update counted once");
    f.controller->observe(update); // begin is still queued; no participation is in calls_.
    update.admission.reset();
    expect(f.controller->testReservations(group) == std::make_pair(std::size_t(0), std::size_t(0)),
           "discard before begin releases reservation");
    f.route->publish(update);
    expect(f.controller->testReservations(group).second == 1, "queued update reserves credit");
    f.route->close(in::LocalState::TransportTerminal, true);
    release->set_value();
    eventually([&] { return f.controller->testReservations(group).second == 0; },
               "route close releases discarded update credit");
}

void groupRtc()
{
    Fixture f;
    auto group = f.open(Entry::Join, 9);
    auto group_info = std::make_shared<RtcUpdate>();
    group_info->group = {9, true, true, false, false, false, false, {}};
    f.reply(f.take(Op::GetGroup), {in::ReplyKind::Group, 0, {}, group_info});
    const auto join = f.take(Op::Join);
    expect(join.request.audio == 77 && join.request.payload == "local-offer", "native engine offer sent");
    f.reply(join, {in::ReplyKind::Text, 0, "remote-answer"});
    f.reply(f.take(Op::LoadParticipants), {in::ReplyKind::Ok});
    eventually([&] { return group->status().was_ready; }, "group RTC activation");
    // Unrelated group updates cannot fill the client route while the actor is busy.
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto gate = release->get_future().share();
    auto other = f.route->resource();
    expect(f.route->post(other, [entered, gate] { entered->set_value(); gate.wait(); }), "route blocker admitted");
    expect(entered->get_future().wait_for(2s) == std::future_status::ready, "route blocker started");
    for (int id = 1000; id < 2000; ++id) {
        RtcUpdate update;
        update.participant.owner.id = id;
        update.participant.present = true;
        f.update(in::UpdateKind::GroupParticipant, 999, std::move(update));
    }
    auto unrelated = f.route->admit(100000, other, in::Lane::Control, 32, 256, {});
    expect(unrelated != nullptr && f.route->status().state == in::LocalState::Open,
           "unrelated group updates preserve the client route and other scope");
    f.route->settle(100000, in::Outcome::Completed, {in::ReplyKind::Ok});
    expect(unrelated->outcome() == in::Outcome::Completed, "other scope completion delivered");
    release->set_value();
    f.member(22, "camera");
    eventually([&] { return group->remoteTracks().size() == 1; }, "camera added while media worker active");
    auto original = group->remoteTracks().front().track;
    RtcUpdate idle;
    idle.participant.owner.id = 23;
    idle.participant.present = true;
    idle.participant.audio = 123;
    idle.participant.muted = true;
    f.update(in::UpdateKind::GroupParticipant, 9, std::move(idle));
    // Thousands of observed audio-only participants must not terminate the
    // session or invalidate a video track already in use.
    for (int base = 1000; base < 2000; base += 10) {
        for (int id = base; id < base + 10; ++id) f.member(id, "", true, true);
        auto barrier = std::make_shared<std::promise<void>>();
        expect(f.route->post(f.route->resource(), [barrier] { barrier->set_value(); }), "topology barrier admitted");
        expect(barrier->get_future().wait_for(2s) == std::future_status::ready, "topology barrier completed");
    }
    expect(group->status().phase == Phase::Active && group->status().topology_dropped > 0,
           "participant saturation is observable without ending the session");
    expect(group->remoteTracks().size() == 1 && group->remoteTracks().front().track == original,
           "existing video track survives participant saturation");
    f.member(88, "priority-camera");
    eventually([&] { return group->remoteTracks().size() == 2; }, "new camera evicts an idle mapping");
    f.member(1999, ""); // An excluded muted listener unmutes with the same nonzero SSRC.
    eventually([&] {
        std::lock_guard lock(f.shared->records->mutex);
        const auto &mapping = f.shared->records->participant_mapping;
        return std::any_of(mapping.begin(), mapping.end(), [](const auto &p) {
            return p.owner.id == 1999 && p.audio == 2099 && !p.muted;
        });
    }, "unmuted excluded participant reaches the engine with its SSRC");
    expect(group->remoteTracks().size() == 2 && group->remoteTracks().front().track == original,
           "camera tracks survive audio admission");
    f.member(88, "priority-camera", false);
    eventually([&] { return group->remoteTracks().size() == 1; }, "departed camera retires independently");
    expect(f.controller->subscription(group, original, VideoSubscription::Quality::Full), "ADD");
    eventually([&] { return group->remoteTracks().front().applied.has_value(); }, "ADD applied");
    const auto initial = group->remoteTracks().front().applied_revision;
    const auto &records = f.shared->records;
    records->defer_subscription = true;
    auto acknowledge = [&] {
        auto release = [&]() -> std::function<void()> {
            std::lock_guard lock(records->mutex);
            return std::exchange(records->pending_subscription, {});
        };
        std::function<void()> completion;
        eventually([&] {
            if (!completion) completion = release();
            return bool(completion);
        }, "engine acknowledgement posted");
        completion();
    };
    expect(f.controller->subscription(group, original, std::nullopt), "DROP");
    eventually([&] {
        const auto track = group->remoteTracks().front();
        return !track.desired && track.subscription_pending && track.applied &&
            track.applied_revision == initial;
    }, "DROP desire changes while applied state stays active");
    acknowledge();
    eventually([&] {
        const auto track = group->remoteTracks().front();
        return !track.desired && !track.subscription_pending && !track.applied &&
            track.applied_revision > initial;
    }, "DROP acknowledged");
    const auto dropped = group->remoteTracks().front().applied_revision;
    expect(f.controller->subscription(group, original, VideoSubscription::Quality::Full), "second ADD");
    eventually([&] {
        const auto track = group->remoteTracks().front();
        return track.desired && track.subscription_pending && !track.applied &&
            track.applied_revision == dropped;
    }, "ADD desire changes before acknowledgement");
    acknowledge();
    eventually([&] {
        const auto track = group->remoteTracks().front();
        return track.desired && !track.subscription_pending && track.applied &&
            track.applied_revision > dropped;
    }, "ADD acknowledged");
    records->defer_subscription = false;
    f.member(33, "camera");
    eventually([&] { return group->remoteTracks().empty(); }, "duplicate endpoint retires ambiguous mapping");
    f.member(33, "camera", false);
    eventually([&] { return group->remoteTracks().size() == 1; }, "unambiguous mapping restored");
    expect(group->remoteTracks().front().track != original, "retired camera never revived");
    f.member(22, "camera", false);
    eventually([&] { return group->remoteTracks().empty(); }, "participant leave retires camera");
    f.member(22, "new-camera");
    eventually([&] { return group->remoteTracks().size() == 1; }, "rejoin with fresh track");
    expect(f.controller->close(group), "group leave admitted");
    f.reply(f.take(Op::Leave), {in::ReplyKind::Ok});
    eventually([&] { return group->drained(); }, "group leave, engine stopped and drained");
    expect(f.empty(), "no administrative end");
}
void groupPresentation()
{
    Fixture f;
    auto group = f.open(Entry::Join, 9);
    auto info = std::make_shared<RtcUpdate>();
    info->group = {9, true, true, false, false, false, false, {}};
    f.reply(f.take(Op::GetGroup), {in::ReplyKind::Group, 0, {}, info});
    f.reply(f.take(Op::Join), {in::ReplyKind::Text, 0, "remote-answer"});
    f.reply(f.take(Op::LoadParticipants), {in::ReplyKind::Ok});
    eventually([&] { return group->status().was_ready; }, "main ready");
    RtcUpdate update;
    update.participant.owner.id = 12;
    update.participant.present = update.participant.self = true;
    update.participant.audio = 77;
    f.update(in::UpdateKind::GroupParticipant, 9, update);
    auto new_screen = [&] {
        auto track = group->media->add(Format::video(640, 360, 30), Direction::Source);
        auto p = std::make_shared<Presentation>(track);
        expect(f.controller->startPresentation(group, p), "start presented to actor");
        return p;
    };

    auto screen = new_screen();
    auto start = f.take(Op::StartPresentation);
    expect(start.request.audio == 78 && start.request.call_id == 9, "secondary distinct SSRC, same call");
    f.reply(start, {in::ReplyKind::Text, 0, "remote-answer"});
    eventually([&] { return screen->status().phase == Phase::Active; }, "screen connected");
    expect(f.controller->stopPresentation(group, screen), "screen stop");
    f.reply(f.take(Op::StopPresentation), {in::ReplyKind::Ok});
    eventually([&] { return screen->status().phase == Phase::Closed && screen->status().engine_stopped; },
               "screen stops independently");
    expect(group->status().phase == Phase::Active && f.shared->records->stopped == 1, "main unchanged");

    update.participant.self = false;
    update.participant.audio = 50;
    update.participant.camera_endpoint = "camera";
    update.participant.camera_groups = {{"SIM",{51}}};
    update.participant.screen_audio = 52;
    update.participant.screen_endpoint = "screen";
    update.participant.screen_groups = {{"SIM",{53}}};
    f.update(in::UpdateKind::GroupParticipant, 9, update);
    eventually([&] { return group->remoteTracks().size() == 2; }, "same owner gets separate video tracks");
    auto tracks = group->remoteTracks();
    expect(!tracks[0].screen && tracks[1].screen, "roles distinct");
    expect(f.controller->subscription(group, tracks[0].track, VideoSubscription::Quality::Full), "camera subscribe");
    expect(f.controller->subscription(group, tracks[1].track, VideoSubscription::Quality::Full), "screen subscribe");
    eventually([&] { return f.shared->records->subscribed == 2; }, "independent subscriptions");
    update.participant.screen_endpoint.clear();
    update.participant.screen_groups.clear();
    update.participant.screen_audio = 0;
    f.update(in::UpdateKind::GroupParticipant, 9, update);
    eventually([&] { return group->remoteTracks().size() == 1; }, "remote screen retired only");
    expect(group->remoteTracks().front().track == tracks.front().track, "camera unchanged");
    update.participant.screen_audio = 52;
    update.participant.screen_endpoint = "camera";
    update.participant.screen_groups = {{"SIM",{53}}};
    f.update(in::UpdateKind::GroupParticipant, 9, update);
    eventually([&] { return group->remoteTracks().empty(); }, "same owner endpoint collision rejected");
    update.participant.screen_endpoint = "screen";
    update.participant.screen_groups = {{"SIM",{51}}};
    const auto previous_rebuild = f.shared->records->subscription_calls.load();
    f.update(in::UpdateKind::GroupParticipant, 9, update);
    eventually([&] { return f.shared->records->subscription_calls > previous_rebuild; }, "SSRC check completed");
    expect(group->remoteTracks().empty(), "same owner SSRC collision rejected");
    update.participant.screen_groups = {{"SIM",{53}}};
    f.update(in::UpdateKind::GroupParticipant, 9, update);
    eventually([&] { return group->remoteTracks().size() == 2; }, "distinct mapping recovered");
    expect(group->remoteTracks().front().track != tracks.front().track, "retired camera never revived");

    auto replacement = new_screen();
    const auto delayed = f.take(Op::StartPresentation);
    expect(f.controller->close(group), "main closes while start is pending");
    f.reply(delayed, {in::ReplyKind::Text, 0, "remote-answer"});
    f.reply(f.take(Op::StopPresentation), {in::ReplyKind::Ok});
    f.reply(f.take(Op::Leave), {in::ReplyKind::Ok});
    eventually([&] { return group->drained() && replacement->status().engine_stopped; }, "late start rolled back before leave");
}

void groupConference()
{
    Fixture f;
    auto session = f.open(Entry::CreateConference, 0);
    f.reply(f.take(Op::GetMe), {in::ReplyKind::Integer, 11});
    const auto create = f.take(Op::CreateConference);
    expect(create.request.payload == "local-offer", "conference uses native engine offer");
    RtcUpdate members;
    members.members = {11, 22, 33};
    f.update(in::UpdateKind::GroupMembership, 9, members);
    f.reply(create, {in::ReplyKind::GroupInfo, 9, "remote-answer"});
    auto state = std::make_shared<RtcUpdate>();
    state->group = {9, true, false, false, false, true, false, {}};
    f.reply(f.take(Op::GetGroup), {in::ReplyKind::Group, 0, {}, state});
    f.reply(f.take(Op::LoadParticipants), {in::ReplyKind::Ok});
    eventually([&] { return session->status().was_ready; }, "conference readiness needs authenticated membership");
    auto bridge = session->crypto();
    expect(bridge && bridge->stats().members == 3, "arbitrary authenticated members");
    CryptoTransform transform;
    {
        std::lock_guard lock(f.shared->records->mutex);
        transform = std::move(f.shared->records->transform);
    }
    expect(bool(transform), "mandatory hook installed");
    const std::vector<std::uint8_t> frame{7, 9, 3};
    expect(transform(frame, 99, false, 0).empty() && f.empty(), "unknown identity fails closed");
    expect(transform(frame, 22, false, 2).empty() && f.empty(), "decrypt prefix rejected");

    std::promise<void> blocked, release;
    auto released = release.get_future().share();
    expect(f.route->post(f.route->resource(), [&] { blocked.set_value(); released.wait(); }), "block actor fixture");
    blocked.get_future().wait();
    auto job = std::async(std::launch::async, [&] { return transform(frame, 22, false, 0); });
    const auto decrypt = f.take(Op::Decrypt);
    expect(decrypt.request.user == 22, "TDLib verifies the authenticated source");
    f.reply(decrypt, {in::ReplyKind::Bytes, 0, "X"});
    const auto output = job.get();
    release.set_value();
    expect(output == std::vector<std::uint8_t>{'X'}, "direct completion bypasses actor and Lua");

    job = std::async(std::launch::async, [&] { return transform(frame, 0, true, 1); });
    const auto late = f.take(Op::Encrypt);
    expect(job.get().empty() && bridge->stats().timeouts == 1, "deadline drops frame");
    expect(bridge->stats().transport.in_flight.requests == 1, "waiter expiry retains transport credit");
    f.reply(late, {in::ReplyKind::Bytes, 0, "X"});
    expect(bridge->stats().transport.late == 1 && bridge->drained(), "late completion retires credit");

    job = std::async(std::launch::async, [&] { return transform(frame, 33, false, 0); });
    const auto bad_data = f.take(Op::Decrypt);
    f.reply(bad_data, {in::ReplyKind::Error, 400, "rejected frame"});
    expect(job.get().empty(), "TDLib rejection fails closed");
    job = std::async(std::launch::async, [&] { return transform(frame, 33, false, 0); });
    f.reply(f.take(Op::Decrypt), {in::ReplyKind::Bytes});
    expect(job.get().empty(), "empty TDLib result fails closed");

    std::vector<Fixture::Sent> delayed;
    for (unsigned i = 0; i < 12; ++i) {
        job = std::async(std::launch::async, [&] { return transform(frame, 0, true, 0); });
        delayed.push_back(f.take(Op::Encrypt));
        expect(job.get().empty(), "no result on deadline");
    }
    expect(transform(frame, 0, true, 0).empty() && f.empty() &&
           bridge->stats().transport.in_flight.requests == 12, "timed out calls consume all crypto credits");
    for (const auto &request : delayed) f.reply(request, {in::ReplyKind::Bytes, 0, "X"});
    expect(bridge->drained(), "all transport credits released");
    delayed.clear();

    const std::vector<std::uint8_t> large(max_crypto_frame, 7);
    for (unsigned i = 0; i < 3; ++i) {
        job = std::async(std::launch::async, [&] { return transform(large, 0, true, 0); });
        delayed.push_back(f.take(Op::Encrypt));
        expect(job.get().empty(), "large request times out");
    }
    expect(transform(large, 0, true, 0).empty() && f.empty() &&
           bridge->stats().transport.in_flight.requests == 3, "byte reservation includes the reply allowance");
    for (const auto &request : delayed) f.reply(request, {in::ReplyKind::Bytes, 0, "X"});

    job = std::async(std::launch::async, [&] { return transform(frame, 33, false, 0); });
    const auto obsolete = f.take(Op::Decrypt);
    members.members = {11, 22, 44};
    f.update(in::UpdateKind::GroupMembership, 9, members);
    f.reply(obsolete, {in::ReplyKind::Bytes, 0, "X"});
    expect(job.get().empty() && !bridge->allows(33) && bridge->allows(44), "new epoch fences old completion");

    job = std::async(std::launch::async, [&] { return transform(frame, 44, false, 0); });
    const auto pending = f.take(Op::Decrypt);
    expect(f.controller->close(session), "close conference");
    f.reply(f.take(Op::Leave), {in::ReplyKind::Ok});
    expect(job.get().empty() && !session->drained(), "leave revokes waiter but cannot release credit");
    f.reply(pending, {in::ReplyKind::Bytes, 0, "X"});
    eventually([&] { return session->drained(); }, "conference leave drains crypto");
    expect(transform(frame, 44, false, 0).empty() && f.empty(), "old hook stays invalid after leave");
}

void broadcastSession()
{
    Fixture f;
    auto session = f.open(Entry::Join, 9);
    auto info = std::make_shared<RtcUpdate>();
    info->group = {9, true, true, false, true, false, false, {}};
    f.reply(f.take(Op::GetGroup), {in::ReplyKind::Group, 0, {}, info});
    const auto join = f.take(Op::Join);
    expect(join.request.muted && !join.request.video, "RTMP join requests only Broadcast RX");
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto gate = release->get_future().share();
    expect(f.route->post(f.route->resource(), [entered, gate] { entered->set_value(); gate.wait(); }),
           "mode transition blocker admitted");
    expect(entered->get_future().wait_for(2s) == std::future_status::ready, "mode transition blocker started");
    f.reply(join, {in::ReplyKind::Text, 0, "unified-answer"});
    f.member(42, "", true, true);
    expect(f.controller->testReservations(session).second == 1, "pre-transition participant reserved");
    release->set_value();
    eventually([&] { return session->status().transport == Connection::Connected; }, "Broadcast engine connected");
    eventually([&] { return f.controller->testReservations(session).second == 0; },
               "unified transition releases discarded participant reservation");
    expect(session->status().effective == GroupMode::Unified && !session->status().was_ready,
           "engine connectivity does not establish Broadcast readiness");
    expect(session->remoteTracks().size() == 1 && session->remoteTracks().front().participant.owner.id == 0,
           "one composite video track without a participant identity");
    auto source = session->broadcast();
    auto onset = source->request(0, [](auto) {});
    f.reply(f.take(Op::StreamEdge), {in::ReplyKind::StreamEdge, 1730000000000LL});
    eventually([&] { return source->stats().edges == 1; }, "live edge measured");
    expect(!session->status().was_ready, "live edge is not a segment");
    const auto cancel = source->request(1730000000000LL, [](auto) {});
    const auto part = f.take(Op::StreamPart);
    expect(part.request.call_id == 9 && part.request.time_offset == 1730000000000LL, "pinned part coordinates");
    expect(f.controller->close(session), "close Broadcast viewer");
    f.reply(f.take(Op::Leave), {in::ReplyKind::Ok});
    expect(!session->drained(), "Broadcast leave retains pending segment");
    f.reply(part, {in::ReplyKind::Bytes, 0, "late"});
    eventually([&] { return session->drained(); }, "Broadcast closes and drains");
    expect(source->stats().segments == 0 && f.empty(), "no stale media and no administrative end");
}

void broadcastFailureDoesNotCloseOtherSession()
{
    Fixture f;
    f.privateState(6, false, CallSnapshot::State::Pending);
    auto attached = f.open(Entry::Attach, 6);
    eventually([&] { return attached->status().signaling_confirmed; }, "independent private attachment");
    auto viewer = f.open(Entry::Join, 9);
    auto info = std::make_shared<RtcUpdate>();
    info->group = {9, true, true, false, true, false, false, {}};
    f.reply(f.take(Op::GetGroup), {in::ReplyKind::Group, 0, {}, info});
    f.reply(f.take(Op::Join), {in::ReplyKind::Text, 0, "unified-answer"});
    eventually([&] { return viewer->status().transport == Connection::Connected; }, "viewer connected");
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto gate = release->get_future().share();
    expect(f.route->post(f.route->resource(), [entered, gate] { entered->set_value(); gate.wait(); }),
           "unified actor blocker admitted");
    expect(entered->get_future().wait_for(2s) == std::future_status::ready, "unified actor blocker started");
    for (int id = 1000; id < 2000; ++id) f.member(id, "");
    expect(f.route->status().state == in::LocalState::Open,
           "irrelevant participant flood cannot close unified Broadcast route");
    release->set_value();
    viewer->broadcast()->request(-1, [](auto) {});
    f.reply(f.take(Op::Leave), {in::ReplyKind::Ok});
    eventually([&] { return viewer->drained(); }, "failed viewer drained");
    const auto state = attached->status();
    expect(f.route->status().state == in::LocalState::Open &&
           state.phase != Phase::Closed && state.phase != Phase::Failed,
           "local Broadcast failure preserves the other participation");
    f.privateState(6, false, CallSnapshot::State::Terminal);
    eventually([&] { return attached->drained(); }, "independent participation drains");
}

void groupQueueOverflowIsScoped()
{
    Fixture f(20s, true, 2); // Match the production route capacity of 192.
    f.privateState(6, false, CallSnapshot::State::Pending);
    auto attached = f.open(Entry::Attach, 6);
    eventually([&] { return attached->status().signaling_confirmed; }, "independent private attachment");
    auto group = f.open(Entry::Join, 9);
    auto info = std::make_shared<RtcUpdate>();
    info->group = {9, true, true, false, false, false, false, {}};
    f.reply(f.take(Op::GetGroup), {in::ReplyKind::Group, 0, {}, info});
    f.reply(f.take(Op::Join), {in::ReplyKind::Text, 0, "remote-answer"});
    f.reply(f.take(Op::LoadParticipants), {in::ReplyKind::Ok});
    eventually([&] { return group->status().was_ready; }, "group connected");
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto gate = release->get_future().share();
    expect(f.route->post(f.route->resource(), [entered, gate] { entered->set_value(); gate.wait(); }),
           "group actor blocker admitted");
    expect(entered->get_future().wait_for(2s) == std::future_status::ready, "group actor blocker started");
    for (int id = 1000; id < 2000; ++id) f.member(id, "", true, true);
    expect(f.route->status().state == in::LocalState::Open && group->status().topology_dropped > 0,
           "untracked audio burst is bounded without ending the group");
    release->set_value();
    auto barrier = std::make_shared<std::promise<void>>();
    expect(f.route->post(f.route->resource(), [barrier] { barrier->set_value(); }), "burst barrier admitted");
    expect(barrier->get_future().wait_for(4s) == std::future_status::ready, "burst processed");
    expect(group->status().phase == Phase::Active, "participant count did not end group");

    auto videos_entered = std::make_shared<std::promise<void>>();
    auto videos_release = std::make_shared<std::promise<void>>();
    auto videos_gate = videos_release->get_future().share();
    expect(f.route->post(f.route->resource(), [videos_entered, videos_gate] {
        videos_entered->set_value(); videos_gate.wait();
    }), "video burst blocker admitted");
    expect(videos_entered->get_future().wait_for(2s) == std::future_status::ready, "video burst blocker started");
    for (int id = 2000; id < 3000; ++id) f.member(id, "bulk-camera");
    expect(f.route->status().state == in::LocalState::Open, "untracked video burst remains bounded");
    videos_release->set_value();
    auto videos_done = std::make_shared<std::promise<void>>();
    auto videos_future = videos_done->get_future();
    bool posted = false;
    const auto admission_deadline = Clock::now() + 2s;
    while (!posted && Clock::now() < admission_deadline) {
        posted = f.route->post(f.route->resource(), [videos_done] { videos_done->set_value(); });
        if (!posted) std::this_thread::sleep_for(1ms);
    }
    expect(posted, "video burst barrier admitted");
    if (videos_future.wait_for(4s) != std::future_status::ready) throw std::runtime_error("video burst processed: route=" + std::to_string(int(f.route->status().state)) + " group=" + std::to_string(int(group->status().phase)));
    expect(group->status().phase == Phase::Active, "video source saturation did not end group");

    // Keep an identity reserved across an ordered leave, rejoin and source
    // retirement, even while the mapping budget is already full.
    auto blocked = std::make_shared<std::promise<void>>();
    auto resume = std::make_shared<std::promise<void>>();
    auto wait = resume->get_future().share();
    expect(f.route->post(f.route->resource(), [blocked, wait] { blocked->set_value(); wait.wait(); }),
           "churn blocker admitted");
    if (blocked->get_future().wait_for(4s) != std::future_status::ready)
        throw std::runtime_error("churn blocker did not start; route=" +
                                 std::to_string(int(f.route->status().state)) +
                                 " group=" + std::to_string(int(group->status().phase)));
    f.member(1000, "", false);
    f.member(1000, "camera-rejoin");
    f.member(1000, "");
    auto churn_done = std::make_shared<std::promise<void>>();
    expect(f.route->post(f.route->resource(), [churn_done] { churn_done->set_value(); }), "churn barrier admitted");
    resume->set_value();
    expect(churn_done->get_future().wait_for(4s) == std::future_status::ready, "churn processed");
    expect(group->remoteTracks().empty() && group->status().phase == Phase::Active,
           "source retirement after rejoin is not lost");

    auto full = std::make_shared<std::promise<void>>();
    auto drain = std::make_shared<std::promise<void>>();
    auto hold = drain->get_future().share();
    expect(f.route->post(f.route->resource(), [full, hold] { full->set_value(); hold.wait(); }),
           "queue blocker admitted");
    expect(full->get_future().wait_for(2s) == std::future_status::ready, "queue blocker started");
    for (int i = 0; i < 192; ++i)
        expect(f.route->post(f.route->resource(), [] {}), "critical queue filled");
    f.member(1000, ""); // Known identities remain critical under saturation.
    expect(f.route->status().state == in::LocalState::Open, "critical overflow scoped to participation");
    drain->set_value();
    f.reply(f.take(Op::Leave), {in::ReplyKind::Ok});
    eventually([&] { return group->drained(); }, "overflowing group drains");
    expect(group->status().error == "group participant update queue saturated", "overflow cause is observable");
    expect(f.route->status().state == in::LocalState::Open && attached->status().phase != Phase::Failed,
           "overflow does not invalidate unrelated participation");
    f.privateState(6, false, CallSnapshot::State::Terminal);
    eventually([&] { return attached->drained(); }, "independent participation drains");
}

} // namespace

bool rtcControlledSmoke()
{
    privateOutgoing();
    privateSignalingBurst();
    privateIncoming();
    timedCreate();
    timedGroupPreparation();
    pendingReservationDuringOpeningAndClose();
    groupRtc();
    groupPresentation();
    groupConference();
    broadcastSession();
    broadcastFailureDoesNotCloseOtherSession();
    groupQueueOverflowIsScoped();
    return true;
}
} // namespace tdlua::media
