// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "tdlua/common/internal_route.h"
#include "tdlua/media/rtc_broadcast.h"
#include "tdlua/media/runtime.h"
#include <deque>
#include <map>

namespace tdlua::media {

enum class RtcKind { Private, Group, Conference };
enum class Entry { Attach, Call, Accept, Join, CreateConference, JoinConference };
inline bool conferenceEntry(Entry entry)
{
    return entry == Entry::CreateConference || entry == Entry::JoinConference;
}

const char *rtcKindName(RtcKind kind);

enum class Phase { Pending, Starting, Active, Closing, Closed, Failed };
enum class RemoteEnd { None, Pending, Confirmed, Uncertain };
enum class CloseReply { None, Pending, Ok, Error, Unknown };

struct RtcOptions {
    Entry entry;
    std::int64_t target = 0;
    bool video = false;
    bool muted = false;
    Sender sender;
    std::string invite_hash;
    std::int64_t chat_id = 0, message_id = 0;
    GroupMode mode = GroupMode::Auto;
};

struct RtcStatus {
    int id = 0;
    RtcKind kind = RtcKind::Private;
    Phase phase = Phase::Pending;
    Connection transport = Connection::Connecting;
    RemoteEnd remote = RemoteEnd::None;
    CloseReply close_reply = CloseReply::None;
    bool signaling_confirmed = false, was_ready = false, engine_stopped = true, muted = false;
    std::uint64_t topology_dropped = 0;
    std::string error;
    GroupMode negotiated = GroupMode::Auto, effective = GroupMode::Auto;
    std::uint64_t serial = 0;
};

struct PresentationStatus {
    Phase phase = Phase::Pending;
    Connection transport = Connection::Connecting;
    bool signaling_confirmed = false, engine_stopped = true, uncertain = false;
    std::string error;
    std::uint64_t serial = 1;
};

class Presentation final {
public:
    explicit Presentation(std::shared_ptr<Track> video) : track(std::move(video)) {}
    PresentationStatus status() const;
    const std::shared_ptr<Track> track;

private:
    friend class RtcController;
    mutable std::mutex mutex_;
    PresentationStatus status_;
    std::unique_ptr<RtcEngine> engine_;
    std::shared_ptr<RtcEngine> stopping_engine_;
    internal::Route::Resource deadline_;
    std::uint32_t audio_ = 0;
    bool stopping_ = false, starting_ = false, owned_ = false, ending_ = false;
    bool seen_remotely_ = false;
    std::atomic<bool> accepts_events_{true};
};

struct RtcRemoteTrack {
    Participant participant;
    std::shared_ptr<Track> track;
    std::optional<VideoSubscription::Quality> desired;
    std::optional<VideoSubscription::Quality> applied;
    bool subscription_pending = false;
    std::uint64_t applied_revision = 0;
    std::uint64_t observation_start = 0;
    bool screen = false;
};

class RtcController;
class Participation final {
public:
    Participation(RtcOptions options, RtcTracks tracks, std::shared_ptr<Session> media,
                  std::shared_ptr<internal::Route> route, internal::Route::Resource scope);
    RtcStatus status() const;
    std::vector<RtcRemoteTrack> remoteTracks() const;
    bool drained() const;
    std::shared_ptr<ConferenceCrypto> crypto() const;
    std::shared_ptr<BroadcastSource> broadcast() const;
    const std::shared_ptr<Session> media;
    const RtcOptions options;

private:
    friend class RtcController;
    using ParticipantKey = std::pair<Sender::Kind, std::int64_t>;
    const RtcTracks tracks_;
    const internal::Route::Resource scope_;
    const std::weak_ptr<internal::Route> route_;
    mutable std::mutex mutex_;
    RtcStatus status_;
    std::vector<RtcRemoteTrack> remote_tracks_; // route mutates, owner snapshots
    std::map<ParticipantKey, Participant> participants_; // route only
    struct ParticipantReservation {
        std::size_t pending = 0;
        bool active = false;
    };
    // Accessed only under RtcController::filter_mutex_. A reservation covers
    // both active mappings and updates already admitted to the ordered route.
    std::map<ParticipantKey, ParticipantReservation> reservations_;
    std::unique_ptr<RtcEngine> engine_;
    std::shared_ptr<RtcEngine> stopping_engine_;
    std::uint64_t subscription_revision_ = 0;
    std::atomic<bool> accepts_engine_events_{true};
    std::atomic<bool> topology_failure_pending_{false};
    bool opening_ = false, closing_ = false, owns_remote_ = false, sent_close_ = false, settled_ = false;
    bool known_terminal_ = false, external_leaving_ = false, joined_seen_ = false;
    Clock::time_point first_connected_{};
    std::shared_ptr<internal::Waiter> opening_request_;
    std::deque<std::string> outgoing_signals_;
    std::size_t outgoing_signal_bytes_ = 0;
    bool signaling_in_flight_ = false;
    std::uint32_t main_audio_ = 0;
    std::optional<Participant> self_;
    std::shared_ptr<Presentation> presentation_;
    std::shared_ptr<ConferenceCrypto> crypto_;
    std::shared_ptr<BroadcastSource> broadcast_;
    bool rtmp_ = false;
    ConferenceCrypto::Members observed_members_; // actor only
};

class RtcController final : public std::enable_shared_from_this<RtcController> {
public:
    using Send = RtcSend;
    struct Engines {
        std::chrono::milliseconds control_timeout{20000};
        std::function<Protocol()> protocol = privateProtocol;
        std::function<std::unique_ptr<RtcEngine>(const CallSnapshot &, const RtcTracks &, RtcCallbacks)> private_call =
            startPrivate;
        std::function<std::unique_ptr<RtcEngine>(const RtcTracks &, RtcCallbacks, bool,
            std::shared_ptr<BroadcastSource>)> group = prepareGroup;
        std::function<std::unique_ptr<RtcEngine>(const std::shared_ptr<Track> &, RtcCallbacks)> presentation =
            preparePresentation;
        std::function<std::unique_ptr<RtcEngine>(const RtcTracks &, RtcCallbacks, bool, CryptoTransform)> conference =
            prepareConference;
    };
    RtcController(Send sender, std::function<void()> wake, Engines engines);
    void bind(const std::shared_ptr<internal::Route> &route) { route_ = route; }
    bool open(const std::shared_ptr<Participation> &call);
    bool close(const std::shared_ptr<Participation> &call);
    bool setPrivateMute(const std::shared_ptr<Participation> &call, bool muted);
    bool subscription(const std::shared_ptr<Participation> &call, const std::shared_ptr<Track> &track,
                      std::optional<VideoSubscription::Quality> quality);
    bool startPresentation(const std::shared_ptr<Participation> &call, const std::shared_ptr<Presentation> &screen);
    bool stopPresentation(const std::shared_ptr<Participation> &call, const std::shared_ptr<Presentation> &screen);
    bool acceptsUpdate(internal::Update &update); // receiver-side prefilter
    bool rejectUpdate(const internal::Update &update); // contain queue overflow to one session
    void observe(const internal::Update &update); // I1 route executor
    void observeCrypto(const internal::Update &update); // receiver, never waits for the actor
    void shutdown(internal::LocalState reason = internal::LocalState::TransportTerminal); // route executor
#ifdef TDLUA_TESTING
    std::pair<std::size_t, std::size_t> testReservations(const std::shared_ptr<Participation> &call);
#endif
private:
    using Call = std::shared_ptr<Participation>;
    using Screen = std::shared_ptr<Presentation>;
    void beginPresentation(const Call &, const Screen &);
    void joinPresentation(const Call &, const Screen &, std::uint32_t, std::string);
    void finishPresentation(const Call &, const Screen &, std::string error = {}, bool remote_gone = false);
    void stopPresentationEngine(const Call &, const Screen &);
    void presentationDeadline(const Call &, const Screen &, const char *);
    void clearPresentationDeadline(const Screen &);
    void changePresentation(const Screen &, const std::function<void(PresentationStatus &)> &);
    using Finish = std::function<void(const Call &, internal::Outcome, const internal::Reply &)>;
    struct KnownCall {
        CallSnapshot state;
        std::deque<std::string> signals;
        std::size_t bytes = 0;
        bool incomplete = false;
    };
    bool post(const Call &call, std::function<void()> run);
    std::shared_ptr<internal::Waiter> send(const Call &call, const RtcRequest &command,
                                         std::size_t limit, Finish done);
    void begin(const Call &call);
    void createOrAccept(const Call &call);
    void watchOpen(const Call &call);
    void inspectGroup(const Call &call);
    void identifyConferenceMember(const Call &call);
    void prepareGroupEngine(const Call &call);
    void bindConference(const Call &call, int id, std::string payload);
    void activateGroup(const Call &call, const std::string &payload);
    void activateBroadcast(const Call &call);
    void broadcastEvent(const Call &call, bool fatal);
    void watchGroupPreparation(const Call &call, std::shared_ptr<internal::Waiter> waiter = {});
    void join(const Call &call, std::uint32_t audio, std::string payload);
    void ingestPrivate(const Call &call, const CallSnapshot &known);
    void ingestSignal(const Call &call, std::string data);
    void queueSignal(const Call &call, std::string data);
    void sendNextSignal(const Call &call);
    void removeNonMembers(const Call &, const ConferenceCrypto::Members &);
    void rebuildGroup(const Call &call);
    void applySubscriptions(const Call &call);
    void closeOnRoute(const Call &call, std::string error = {}, bool remote_terminal = false);
    void sendClose(const Call &call);
    void stopEngine(const Call &call);
    void change(const Call &call, const std::function<void(RtcStatus &)> &write);
    RtcCallbacks callbacks(const Call &call);
    void handleEngineState(const Call &call, Connection connection);
    Call find(RtcKind kind, int id) const;

    const Send sender_;
    const std::function<void()> wake_;
    const Engines engines_;
    std::weak_ptr<internal::Route> route_;
    std::vector<Call> calls_; // route executor only
    std::mutex filter_mutex_;
    std::vector<std::weak_ptr<Participation>> filter_calls_;
    std::map<int, KnownCall> known_;
    // Receiver-side snapshots also cover membership arriving before the join reply.
    std::mutex conference_mutex_;
    std::map<int, ConferenceCrypto::Members> memberships_;
    std::weak_ptr<ConferenceCrypto> live_crypto_;
    int crypto_call_id_ = 0;
};

const char *phaseName(Phase phase);
const char *connectionName(Connection connection);
const char *remoteEndName(RemoteEnd remote);
const char *closeReplyName(CloseReply reply);

} // namespace tdlua::media
