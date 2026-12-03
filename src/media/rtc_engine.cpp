// SPDX-License-Identifier: BSD-3-Clause
#include "tdlua/media/rtc_engine.h"
#include "tdlua/media/rtc_broadcast.h"
#include "tdlua/media/tgcalls.h"

#include "InstanceImpl.h"
#include "PlatformContext.h"
#include "StaticThreads.h"
#include "VideoCaptureInterface.h"
#include "VideoCapturerInterface.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "group/GroupInstanceCustomImpl.h"
#include "group/GroupJoinPayload.h"
#include "group/GroupJoinPayloadInternal.h"
#include "third-party/json11.hpp"
#include "platform/PlatformInterface.h"
#include "platform/tdesktop/VideoCapturerTrackSource.h"
#include "v2/InstanceV2Impl.h"
#include "v2/InstanceV2ReferenceImpl.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>

namespace tdlua::media {
namespace {
using namespace std::chrono_literals;
using VideoSink = rtc::VideoSinkInterface<webrtc::VideoFrame>;
using VideoTrackSource = webrtc::VideoTrackSourceInterface;

class CaptureContext final : public tgcalls::PlatformContext {
public:
    explicit CaptureContext(std::shared_ptr<VideoSource> source) : source(std::move(source)) {}
    const std::shared_ptr<VideoSource> source;
};

class TrackCapturer final : public tgcalls::VideoCapturerInterface, public VideoSink {
public:
    TrackCapturer(std::shared_ptr<VideoSource> source, std::shared_ptr<VideoSink> sink,
                  std::function<void(tgcalls::VideoState)> changed)
        : source_(std::move(source)), sink_(std::move(sink)), changed_(std::move(changed))
    {
        source_->interface().AddOrUpdateSink(this, {});
    }
    ~TrackCapturer() override { source_->interface().RemoveSink(this); }
    void setState(tgcalls::VideoState state) override {
        active_ = state == tgcalls::VideoState::Active;
        if (changed_) changed_(state);
    }
    void setPreferredCaptureAspectRatio(float) override {}
    void setUncroppedOutput(std::shared_ptr<VideoSink> sink) override {
        preview_.store(std::move(sink));
    }
    int getRotation() override { return 0; }
    void OnFrame(const webrtc::VideoFrame &frame) override {
        if (!active_) return;
        sink_->OnFrame(frame);
        if (auto preview = preview_.load()) preview->OnFrame(frame);
    }
private:
    std::shared_ptr<VideoSource> source_;
    std::shared_ptr<VideoSink> sink_;
    std::atomic<std::shared_ptr<VideoSink>> preview_;
    std::function<void(tgcalls::VideoState)> changed_;
    std::atomic<bool> active_{false};
};

class LuaPlatform final : public tgcalls::PlatformInterface {
public:
    std::unique_ptr<webrtc::VideoEncoderFactory> makeVideoEncoderFactory(bool, bool) override {
        return webrtc::CreateBuiltinVideoEncoderFactory();
    }
    std::unique_ptr<webrtc::VideoDecoderFactory> makeVideoDecoderFactory() override {
        return webrtc::CreateBuiltinVideoDecoderFactory();
    }
    bool supportsEncoding(const std::string &name) override { return name == "VP8" || name == "H264"; }
    webrtc::scoped_refptr<VideoTrackSource> makeVideoSource(rtc::Thread *, rtc::Thread *) override {
        return webrtc::scoped_refptr<VideoTrackSource>(new rtc::RefCountedObject<tgcalls::VideoCapturerTrackSource>());
    }
    void adaptVideoSource(webrtc::scoped_refptr<VideoTrackSource>, int, int, int) override {}
    std::unique_ptr<tgcalls::VideoCapturerInterface> makeVideoCapturer(
        webrtc::scoped_refptr<VideoTrackSource> target, std::string,
        std::function<void(tgcalls::VideoState)> changed, std::function<void(tgcalls::PlatformCaptureInfo)>,
        std::shared_ptr<tgcalls::PlatformContext> context, std::pair<int, int> &resolution) override
    {
        // VideoCaptureInterfaceImpl still owns the object on the tgcalls media thread.
        // Our pacer only feeds the upstream VideoBroadcaster.
        const auto capture = std::static_pointer_cast<CaptureContext>(context);
        if (!capture || !target) return {};
        resolution = {0, 0}; // Application supplies the frame geometry.
        auto sink = static_cast<tgcalls::VideoCapturerTrackSource &>(*target).sink();
        return std::make_unique<TrackCapturer>(capture->source, std::move(sink), std::move(changed));
    }
};

void registerPrivateFactories()
{
    static const bool registered = [] {
        tgcalls::Register<tgcalls::InstanceImpl>();
        tgcalls::Register<tgcalls::InstanceV2Impl>();
        tgcalls::Register<tgcalls::InstanceV2ReferenceImpl>();
        return true;
    }();
    (void)registered;
}

class EngineMedia {
public:
    explicit EngineMedia(const RtcTracks &tracks, bool audio_enabled = true)
        : audio(audio_enabled ? std::make_shared<AudioDevice>(tracks.audio_tx, tracks.audio_rx) : nullptr),
          video(tracks.video_tx ? videoSource(tracks.video_tx) : nullptr),
          rx(tracks.video_rx ? std::shared_ptr<VideoSink>(videoSink(tracks.video_rx)) : nullptr),
          video_fps(tracks.video_tx ? tracks.video_tx->format.fps : 0)
    {}
    void startVideo() {
        if (video && !pacer.joinable()) {
            pacer = std::jthread([source = video, period = 1s / double(video_fps)](std::stop_token stop) {
                const auto step = std::chrono::duration_cast<Clock::duration>(period);
                auto next = Clock::now();
                while (!stop.stop_requested()) {
                    source->push();
                    next = std::max(next + step, Clock::now());
                    std::this_thread::sleep_until(next);
                }
            });
        }
    }
    void stopVideo() {
        if (pacer.joinable()) {
            pacer.request_stop();
            pacer.join();
        }
    }
    auto admCreator() const {
        return [owner = audio](webrtc::TaskQueueFactory *) {
            return webrtc::scoped_refptr<webrtc::AudioDeviceModule>(&owner->module());
        };
    }

    std::shared_ptr<AudioDevice> audio;
    std::shared_ptr<VideoSource> video;
    std::shared_ptr<VideoSink> rx;
private:
    const unsigned video_fps;
    std::jthread pacer;
};

void synchronize(const std::shared_ptr<tgcalls::Threads> &threads)
{
    threads->getMediaThread()->BlockingCall([] {});
    threads->getNetworkThread()->BlockingCall([] {});
    threads->getWorkerThread()->BlockingCall([] {});
    threads->getMediaThread()->BlockingCall([] {});
}

std::string hex(const std::string &bytes)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string encoded;
    encoded.reserve(bytes.size() * 2);
    for (unsigned char byte : bytes) {
        encoded += digits[byte >> 4];
        encoded += digits[byte & 15];
    }
    return encoded;
}

tgcalls::Descriptor privateDescriptor(const CallSnapshot &call, const std::string &version,
                                      const EngineMedia &io, RtcCallbacks callbacks)
{
    auto key = std::make_shared<std::array<std::uint8_t, 256>>();
    std::copy_n(call.key.begin(), key->size(), key->begin());
    tgcalls::Descriptor desc{.version = version, .encryptionKey = {key, call.outgoing}};
    desc.config.initializationTimeout = 30;
    desc.config.receiveTimeout = 20;
    desc.config.enableP2P = call.allow_p2p;
    desc.config.maxApiLayer = call.protocol.max_layer;
    desc.config.customParameters = call.custom_parameters;
    desc.config.preferredVideoCodecs = {"VP8"};
    desc.initialNetworkType = tgcalls::NetworkType::WiFi;
    desc.createAudioDeviceModule = io.admCreator();
    if (io.video) {
        desc.videoCapture = tgcalls::VideoCaptureInterface::Create(tgcalls::StaticThreads::getThreads(),
            {}, false, std::make_shared<CaptureContext>(io.video));
    }
    desc.stateUpdated = [state = std::move(callbacks.connection)](tgcalls::State value) {
        if (!state) return;
        switch (value) {
        case tgcalls::State::Failed: state(Connection::Failed); break;
        case tgcalls::State::Established: state(Connection::Connected); break;
        case tgcalls::State::Reconnecting: state(Connection::Reconnecting); break;
        default: state(Connection::Connecting); break;
        }
    };
    desc.signalingDataEmitted = [signal = std::move(callbacks.signal)](const auto &data) {
        if (signal) signal(data.size() <= max_signal ? std::string(data.begin(), data.end()) : std::string{});
    };
    std::map<std::int64_t, std::uint8_t> reflector_ids;
    for (const auto &server : call.servers) if (server.reflector) reflector_ids.try_emplace(server.id, 0);
    if (reflector_ids.size() > 255) throw std::invalid_argument("media: too many call reflectors");
    unsigned next = 0;
    for (auto &[id, index] : reflector_ids) index = std::uint8_t(++next);
    for (const auto &server : call.servers) {
        if (server.port <= 0 || server.port > 65535) continue;
        const auto port = static_cast<std::uint16_t>(server.port);
        if (server.reflector) {
            if (server.peer_tag.size() != 16 || (server.ipv4.empty() && server.ipv6.empty())) continue;
            tgcalls::Endpoint endpoint{server.id, {server.ipv4, server.ipv6}, port,
                server.tcp ? tgcalls::EndpointType::TcpRelay : tgcalls::EndpointType::UdpRelay};
            std::copy_n(server.peer_tag.begin(), 16, endpoint.peerTag);
            desc.endpoints.push_back(endpoint);
        }
        for (const auto *host : {&server.ipv4, &server.ipv6}) {
            if (host->empty()) continue;
            if (server.reflector) {
                desc.rtcServers.push_back({reflector_ids.at(server.id), *host, port,
                    "reflector", hex(server.peer_tag), true, server.tcp});
            } else {
                if (server.stun) desc.rtcServers.push_back({0, *host, port, {}, {}, false, false});
                if (server.turn) desc.rtcServers.push_back({0, *host, port,
                    server.username, server.password, true, false});
            }
        }
    }
    return desc;
}

class PrivateEngine final : public RtcEngine {
public:
    PrivateEngine(const CallSnapshot &call, const RtcTracks &tracks, RtcCallbacks callbacks)
        : io_(tracks)
    {
        const auto local = privateProtocol();
        const auto selected = std::find_first_of(call.protocol.versions.begin(), call.protocol.versions.end(),
                                                local.versions.begin(), local.versions.end());
        if (selected == call.protocol.versions.end() || call.key.size() != 256 ||
            call.state != CallSnapshot::State::Ready)
            throw std::invalid_argument("media: unsupported private call parameters");
        engine_ = tgcalls::Meta::Create(*selected, privateDescriptor(call, *selected, io_, std::move(callbacks)));
        if (!engine_) throw std::runtime_error("media: private factory refused protocol");
        if (io_.rx) engine_->setIncomingVideoOutput(io_.rx);
        io_.startVideo();
    }
    void signal(std::string data) override {
        engine_->receiveSignalingData(std::vector<std::uint8_t>(data.begin(), data.end()));
    }
    void setMuted(bool muted) override { engine_->setMuteMicrophone(muted); }
    void joinPayload(std::function<void(std::uint32_t, std::string)>) override {}
    bool applyJoin(std::string) override { return false; }
    void participants(std::vector<Participant>) override {}
    void subscribe(std::vector<VideoSubscription>, std::function<void()>) override {}
    void stop() override {
        if (!engine_) return;
        io_.stopVideo();
        auto stopped = std::make_shared<std::promise<void>>();
        engine_->stop([stopped](tgcalls::FinalState) { stopped->set_value(); });
        stopped->get_future().wait();
        engine_.reset();
        synchronize(tgcalls::StaticThreads::getThreads());
        if (io_.audio) io_.audio->stop();
    }
private:
    EngineMedia io_;
    std::unique_ptr<tgcalls::Instance> engine_;
};

using Descriptions = std::vector<tgcalls::MediaChannelDescription>;
class AudioRequest final : public tgcalls::RequestMediaChannelDescriptionTask {
public:
    void cancel() override { cancelled = true; }
    std::atomic<bool> cancelled{false};
};

class AudioMapping final {
public:
    using Callback = std::function<void(Descriptions &&)>;
    std::shared_ptr<AudioRequest> request(const std::vector<std::uint32_t> &sources, Callback completion) {
        auto task = std::make_shared<AudioRequest>();
        Descriptions result;
        {
            std::lock_guard lock(mutex_);
            result = resolve(sources);
            std::erase_if(waiting_, [](const auto &request) { return request.task->cancelled.load(); });
            if (result.empty() && !closed_ && waiting_.size() < 64 && sources.size() <= 128) {
                waiting_.push_back({task, sources, std::move(completion)});
                return task;
            }
        }
        completion(std::move(result));
        return task;
    }
    void update(std::vector<Participant> present) {
        std::vector<std::pair<Pending, Descriptions>> ready;
        {
            std::lock_guard lock(mutex_);
            present_ = std::move(present);
            for (auto it = waiting_.begin(); it != waiting_.end();) {
                if (it->task->cancelled) {
                    it = waiting_.erase(it);
                    continue;
                }
                auto result = resolve(it->sources);
                if (result.empty()) { ++it; continue; }
                ready.emplace_back(std::move(*it), std::move(result));
                it = waiting_.erase(it);
            }
        }
        for (auto &[request, data] : ready)
            if (!request.task->cancelled) request.completion(std::move(data));
    }
    void close() {
        std::vector<Pending> pending;
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
            pending.swap(waiting_);
            present_.clear();
        }
        for (auto &request : pending)
            if (!request.task->cancelled) request.completion({});
    }
private:
    struct Pending { std::shared_ptr<AudioRequest> task; std::vector<std::uint32_t> sources; Callback completion; };
    Descriptions resolve(const std::vector<std::uint32_t> &sources) const {
        Descriptions found;
        for (auto source : sources) {
            const Participant *owner = nullptr;
            for (const auto &participant : present_) {
                if (!source || participant.audio != source) continue;
                if (owner) { owner = nullptr; break; }
                owner = &participant;
            }
            if (owner) found.push_back({tgcalls::MediaChannelDescription::Type::Audio, source,
                owner->owner.kind == Sender::Kind::User ? owner->owner.id : 0, {}});
        }
        return found;
    }
    std::mutex mutex_;
    bool closed_ = false;
    std::vector<Participant> present_;
    std::vector<Pending> waiting_;
};

class BroadcastToken final : public tgcalls::BroadcastPartTask {
public:
    explicit BroadcastToken(BroadcastSource::Cancel cancelled) : cancelled_(std::move(cancelled)) {}
    void cancel() override { if (cancelled_) cancelled_->store(true); }
private:
    BroadcastSource::Cancel cancelled_;
};

class GroupEngine final : public RtcEngine {
public:
    GroupEngine(const RtcTracks &tracks, RtcCallbacks callbacks, bool muted, bool screen = false, CryptoTransform crypto = {},
                std::shared_ptr<BroadcastSource> broadcast = {})
        : io_(tracks, !screen), threads_(tgcalls::Threads::getThreads()), mapping_(std::make_shared<AudioMapping>()),
          broadcast_(std::move(broadcast))
    {
        tgcalls::GroupInstanceDescriptor desc{};
        desc.threads = threads_;
        desc.config.need_log = false;
        desc.disableIncomingChannels = screen;
        desc.isConference = bool(crypto);
        desc.e2eEncryptDecrypt = std::move(crypto);
        if (!screen) desc.createAudioDeviceModule = io_.admCreator();
        desc.disableAudioInput = !tracks.audio_tx;
        if (broadcast_) {
            desc.requestCurrentTime = [source = broadcast_](auto done) {
                return std::make_shared<BroadcastToken>(source->request(0, [done = std::move(done)](auto part) {
                    done(part.edge);
                }));
            };
            desc.requestVideoBroadcastPart = [source = broadcast_](auto timestamp, auto duration, auto channel,
                                                                   auto quality, auto done) {
                if (timestamp <= 0 || timestamp >= 9007199254740992LL || duration != 1000 || channel != 1 ||
                    quality != tgcalls::VideoChannelDescription::Quality::Full) {
                    return std::make_shared<BroadcastToken>(source->request(-1, {}));
                }
                return std::make_shared<BroadcastToken>(source->request(timestamp,
                    [done = std::move(done)](BroadcastSource::Part part) {
                        tgcalls::BroadcastPart result;
                        result.timestampMilliseconds = part.timestamp;
                        if (part.status == BroadcastSource::Status::Ready) {
                            result.status = tgcalls::BroadcastPart::Status::Success;
                            result.data.assign(part.bytes.begin(), part.bytes.end());
                        } else result.status = part.status == BroadcastSource::Status::Resync
                            ? tgcalls::BroadcastPart::Status::ResyncNeeded : tgcalls::BroadcastPart::Status::NotReady;
                        done(std::move(result));
                    }));
            };
        }
        desc.networkStateUpdated = [state = std::move(callbacks.connection), broadcast = bool(broadcast_)](auto status) {
            if (!state) return;
            if (!broadcast && status.connectionMode == tgcalls::GroupConnectionMode::GroupConnectionModeBroadcast)
                state(Connection::Failed);
            else state(status.isConnected ? Connection::Connected : Connection::Connecting);
        };
        desc.requestMediaChannelDescriptions = [mapping = mapping_](const auto &sources, auto completion) {
            return mapping->request(sources, std::move(completion));
        };
        if (io_.video) {
            desc.videoContentType = screen ? tgcalls::VideoContentType::Screencast : tgcalls::VideoContentType::Generic;
            desc.videoCodecPreferences = {tgcalls::VideoCodecName::VP8};
            desc.getVideoSource = [source = io_.video] {
                return webrtc::scoped_refptr<VideoTrackSource>(&source->interface());
            };
        }
        engine_ = std::make_unique<tgcalls::GroupInstanceCustomImpl>(std::move(desc));
        engine_->setIsMuted(muted);
    }
    void signal(std::string) override {}
    void setMuted(bool muted) override { engine_->setIsMuted(muted); }
    void joinPayload(std::function<void(std::uint32_t, std::string)> reply) override {
        engine_->emitJoinPayload([reply = std::move(reply)](const auto &payload) {
            reply(payload.audioSsrc, payload.json);
        });
    }
    GroupMode joinMode(const std::string &reply, bool rtmp) const override {
        std::string error;
        const auto value = json11::Json::parse(reply, error);
        if (!error.empty() || !value.is_object()) return GroupMode::Unsupported;
        const auto &fields = value.object_items();
        const auto stream = fields.find("stream");
        if (stream == fields.end() || (stream->second.is_bool() && !stream->second.bool_value()))
            return rtmp ? GroupMode::Unsupported : GroupMode::Rtc;
        if (!stream->second.bool_value()) return GroupMode::Unsupported;
        const auto flag = fields.find("rtmp");
        if (flag != fields.end()) return flag->second.bool_value() ? GroupMode::Unified : GroupMode::Unsupported;
        return rtmp ? GroupMode::Unified : GroupMode::Unsupported;
    }
    bool startBroadcast(const std::shared_ptr<Track> &track) override {
        if (!broadcast_ || !track) return false;
        unified_sink_ = io_.rx ? io_.rx : std::shared_ptr<VideoSink>(videoSink(track));
        engine_->setIsMuted(true);
        engine_->addIncomingVideoOutput("unified", unified_sink_);
        engine_->setConnectionMode(tgcalls::GroupConnectionMode::GroupConnectionModeBroadcast, false, true);
        return true;
    }
    bool applyJoin(std::string reply) override {
        if (reply.empty() || reply.size() > max_join_payload) return false;
        auto parameters = tgcalls::GroupJoinResponsePayload::parse(reply);
        if (!parameters || parameters->transport.ufrag.empty() || parameters->transport.pwd.empty() ||
            parameters->transport.fingerprints.empty() || parameters->transport.candidates.empty()) return false;
        engine_->setConnectionMode(tgcalls::GroupConnectionMode::GroupConnectionModeRtc, false, false);
        engine_->setJoinResponsePayload(reply);
        io_.startVideo();
        return true;
    }
    void participants(std::vector<Participant> present) override { mapping_->update(std::move(present)); }
    void subscribe(std::vector<VideoSubscription> wanted, std::function<void()> applied = {}) override {
        std::vector<tgcalls::VideoChannelDescription> channels;
        std::map<std::string, Output> retained;
        for (const auto &item : wanted) {
            const auto &p = item.participant;
            const auto mapping = videoMapping(p, item.screen);
            auto current = attached_.find(mapping.endpoint);
            if (current != attached_.end() && current->second.track == item.track) {
                retained.emplace(mapping.endpoint, std::move(current->second));
                attached_.erase(current);
            } else {
                auto enabled = std::make_shared<std::atomic<bool>>(true);
                auto sink = std::shared_ptr<VideoSink>(videoSink(item.track, enabled));
                engine_->addIncomingVideoOutput(mapping.endpoint, sink);
                retained.emplace(mapping.endpoint, Output{item.track, std::move(sink), std::move(enabled)});
            }
            tgcalls::VideoChannelDescription description;
            description.audioSsrc = mapping.audio;
            description.endpointId = mapping.endpoint;
            description.userId = p.owner.kind == Sender::Kind::User ? p.owner.id : 0;
            description.maxQuality = static_cast<tgcalls::VideoChannelDescription::Quality>(item.max_quality);
            for (const auto &group : mapping.groups)
                description.ssrcGroups.push_back({group.semantics, group.sources});
            channels.push_back(std::move(description));
        }
        for (auto &[endpoint, old] : attached_) old.enabled->store(false);
        attached_ = std::move(retained);
        engine_->setRequestedVideoChannels(std::move(channels));
        // The pinned implementation posts the change to this same media thread.
        if (applied) threads_->getMediaThread()->PostTask(std::move(applied));
    }
    void stop() override {
        if (!engine_) return;
        io_.stopVideo();
        subscribe({});
        mapping_->close();
        auto stopped = std::make_shared<std::promise<void>>();
        engine_->stop([stopped] { stopped->set_value(); });
        stopped->get_future().wait();
        engine_.reset();
        synchronize(threads_);
        if (io_.audio) io_.audio->stop();
    }
private:
    struct Output {
        std::shared_ptr<Track> track;
        std::shared_ptr<VideoSink> sink;
        std::shared_ptr<std::atomic<bool>> enabled;
    };
    EngineMedia io_;
    const std::shared_ptr<tgcalls::Threads> threads_;
    const std::shared_ptr<AudioMapping> mapping_;
    const std::shared_ptr<BroadcastSource> broadcast_;
    std::shared_ptr<VideoSink> unified_sink_;
    std::map<std::string, Output> attached_;
    std::unique_ptr<tgcalls::GroupInstanceCustomImpl> engine_;
};
} // namespace

Protocol privateProtocol()
{
    registerPrivateFactories();
    auto versions = tgcalls::Meta::Versions();
    std::reverse(versions.begin(), versions.end());
    return {65, tgcalls::Meta::MaxLayer(), std::move(versions)};
}

std::unique_ptr<RtcEngine> startPrivate(const CallSnapshot &call, const RtcTracks &tracks,
                                       RtcCallbacks callbacks)
{
    return std::make_unique<PrivateEngine>(call, tracks, std::move(callbacks));
}

std::unique_ptr<RtcEngine> prepareGroup(const RtcTracks &tracks, RtcCallbacks callbacks, bool muted,
                                         std::shared_ptr<BroadcastSource> broadcast)
{
    return std::make_unique<GroupEngine>(tracks, std::move(callbacks), muted, false, CryptoTransform{},
                                         std::move(broadcast));
}

std::unique_ptr<RtcEngine> prepareConference(const RtcTracks &tracks, RtcCallbacks callbacks, bool muted,
                                             CryptoTransform crypto)
{
    if (!crypto) throw std::invalid_argument("conference requires a media transformer");
    return std::make_unique<GroupEngine>(tracks, std::move(callbacks), muted, false, std::move(crypto));
}

std::unique_ptr<RtcEngine> preparePresentation(const std::shared_ptr<Track> &track, RtcCallbacks callbacks)
{
    RtcTracks tracks;
    tracks.video_tx = track;
    return std::make_unique<GroupEngine>(tracks, std::move(callbacks), true, true);
}

#ifdef TDLUA_TESTING
bool broadcastFixtureSmoke(const std::string &fixture)
{
    if (!validUnifiedPart(fixture) || validUnifiedPart(fixture.substr(0, 20))) return false;
    namespace in = internal;
    auto route = std::make_shared<in::Route>(std::make_shared<in::Budget>(), in::Route::Options{}, [] {});
    struct CloseRoute {
        std::shared_ptr<in::Route> route;
        ~CloseRoute() { route->close(in::LocalState::TransportTerminal, true); }
    } close_route{route};
    route->start();
    std::uint64_t id = 0;
    bool not_ready = true;
    const auto source = std::make_shared<BroadcastSource>(route,
        [&](const auto &owner, const auto &scope, const RtcRequest &request, auto limit, auto done) {
            const auto token = ++id;
            auto waiter = owner->admit(token, scope, in::Lane::Broadcast, request.charge(), limit, std::move(done));
            if (!waiter) return waiter;
            if (request.op == RtcRequest::Op::StreamEdge)
                owner->settle(token, in::Outcome::Completed, {in::ReplyKind::StreamEdge, 1700000010000LL});
            else if (std::exchange(not_ready, false))
                owner->settle(token, in::Outcome::Completed, {in::ReplyKind::Error, 400, "TIME_TOO_BIG"});
            else owner->settle(token, in::Outcome::Completed, {in::ReplyKind::Bytes, 0, fixture});
            return waiter;
        }, 1, [](bool) {});
    auto budget = clientBudget();
    auto make = [&](Format format, bool dynamic) {
        Options options;
        options.format = format;
        options.direction = Direction::Sink;
        options.dynamic_video = dynamic;
        auto track = std::make_shared<Track>(format, Direction::Sink);
        if (!track->attach(std::make_shared<Endpoint>(options), budget))
            throw std::runtime_error("unable to create test sink");
        return track;
    };
    RtcTracks tracks;
    tracks.audio_rx = make(Format::audio(), false);
    tracks.video_rx = make(Format::video(640, 360, 25), true);
    auto engine = prepareGroup(tracks, {}, true, source);
    if (engine->joinMode(R"({"stream":true,"rtmp":true})", false) != GroupMode::Unified ||
        engine->joinMode(R"({"stream":true})", false) != GroupMode::Unsupported ||
        engine->joinMode(R"({"stream":false})", true) != GroupMode::Unsupported ||
        !engine->startBroadcast(tracks.video_rx)) return false;
    bool audio = false, video = false;
    const auto end = Clock::now() + 8s;
    while ((!audio || !video) && Clock::now() < end) {
        if (auto pcm = tracks.audio_rx->endpoint()->pull())
            audio |= pcm->bytes == 960 && std::any_of(pcm->data.begin(), pcm->data.end(),
                                                        [](auto byte) { return byte != 0; });
        if (auto frame = tracks.video_rx->endpoint()->pull())
            video |= frame->video_format.has_value();
        std::this_thread::sleep_for(5ms);
    }
    std::promise<void> invalidated;
    if (!route->post(route->resource(), [source, &invalidated] { source->stop(); invalidated.set_value(); }))
        throw std::runtime_error("unable to stop Broadcast fixture");
    invalidated.get_future().wait();
    engine->stop();
    route->close(in::LocalState::TransportTerminal, true);
    const auto stats = source->stats();
    return audio && video && stats.not_ready > 0 && stats.edges > 0 && stats.segments > 0 && source->drained();
}

bool rtcFactorySmoke()
{
    const RtcTracks tracks{std::make_shared<Track>(Format::audio(), Direction::Source),
                           std::make_shared<Track>(Format::audio(), Direction::Sink),
                           std::make_shared<Track>(Format::video(64, 48, 30), Direction::Source),
                           std::make_shared<Track>(Format::video(64, 48, 30), Direction::Sink)};
    auto group = prepareGroup(tracks, {}, true);
    auto screen = preparePresentation(tracks.video_tx, {});
    try {
        prepareConference(tracks, {}, true, {});
        return false;
    } catch (const std::invalid_argument &) {}
    auto encrypted = prepareConference(tracks, {}, true,
        [](const auto &, auto, auto, auto) { return std::vector<std::uint8_t>{}; });
    const auto emit = [](RtcEngine &engine) {
        std::promise<std::pair<std::uint32_t, std::string>> payload;
        engine.joinPayload([&](std::uint32_t source, std::string offer) {
            payload.set_value({source, std::move(offer)});
        });
        return payload.get_future().get();
    };
    const auto main_payload = emit(*group);
    const auto screen_payload = emit(*screen);
    const auto conference_payload = emit(*encrypted);
    encrypted->stop();
    encrypted.reset();
    screen->stop();
    screen.reset();
    group->stop();
    group.reset();

    CallSnapshot sample;
    sample.id = 1;
    sample.state = CallSnapshot::State::Ready;
    sample.outgoing = true;
    sample.video = true;
    sample.key.assign(256, '\x17');
    sample.protocol = privateProtocol();
    if (sample.protocol.versions.empty()) return false;
    auto engine = startPrivate(sample, tracks, {});
    engine->stop();
    return main_payload.first && screen_payload.first && main_payload.first != screen_payload.first &&
           !main_payload.second.empty() && !screen_payload.second.empty() &&
           conference_payload.first && !conference_payload.second.empty();
}
#endif
} // namespace tdlua::media

std::unique_ptr<tgcalls::PlatformInterface> tgcalls::CreatePlatformInterface()
{
    return std::make_unique<tdlua::media::LuaPlatform>();
}
