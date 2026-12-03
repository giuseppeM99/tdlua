// SPDX-License-Identifier: BSD-3-Clause
#include "tdlua/media/tgcalls.h"

#include "tgcalls/FakeAudioDeviceModule.h"
#include "api/video/i420_buffer.h"
#include "common_video/include/video_frame_buffer.h"
#include "media/base/video_broadcaster.h"
#include "pc/video_track_source.h"
#include "rtc_base/ref_counted_object.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <thread>

namespace tdlua::media {
using namespace std::chrono_literals;
namespace {
class AdapterTrack final {
public:
    explicit AdapterTrack(std::shared_ptr<Track> track) : track_(std::move(track)) { track_->retainAdapter(); }
    ~AdapterTrack() { track_->releaseAdapter(); }
    AdapterTrack(const AdapterTrack &) = delete;
    AdapterTrack &operator=(const AdapterTrack &) = delete;
    Track *operator->() const { return track_.get(); }
private:
    const std::shared_ptr<Track> track_;
};

class Recorder final : public tgcalls::FakeAudioDeviceModule::Recorder {
public:
    explicit Recorder(std::shared_ptr<Track> track) : track_(std::move(track)) {}
    tgcalls::AudioFrame Record() override
    {
        auto access = track_->tryEndpoint();
        auto source = access.value;
        // Keep any remainder across the 10 ms requests. A detached endpoint
        // changes identity and invalidates the remainder before it is read.
        if (access.status != Track::Access::Status::Contended && source != source_) {
            current_.reset(); offset_ = 0; source_ = source;
        }
        auto *dst = reinterpret_cast<std::uint8_t *>(samples_.data());
        std::size_t written = 0;
        while (source && written < 960) {
            if (!current_) current_ = source->pull(true);
            if (!current_) break;
            const auto count = std::min<std::size_t>(960 - written, current_->bytes - offset_);
            std::memcpy(dst + written, current_->data.data() + offset_, count);
            written += count;
            offset_ += count;
            if (offset_ == current_->bytes) { current_.reset(); offset_ = 0; }
        }
        if (written != 960) {
            std::memset(dst + written, 0, 960 - written);
            if (source) source->underrun();
        }
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        for (auto &sample : samples_) {
            auto *p = reinterpret_cast<unsigned char *>(&sample);
            std::swap(p[0], p[1]);
        }
#endif
        tgcalls::AudioFrame frame{};
        frame.audio_samples = samples_.data();
        frame.num_samples = samples_.size();
        frame.bytes_per_sample = 2;
        frame.num_channels = 1;
        frame.samples_per_sec = 48000;
        return frame;
    }
private:
    const AdapterTrack track_;
    std::array<std::int16_t, 480> samples_{};
    std::shared_ptr<Endpoint> source_;
    FramePtr current_;
    std::size_t offset_ = 0;
};

class Renderer final : public tgcalls::FakeAudioDeviceModule::Renderer {
public:
    explicit Renderer(std::shared_ptr<Track> track) : track_(std::move(track)) {}
    bool Render(const tgcalls::AudioFrame &samples) override
    {
        // Fake ADM passes samples_out from NeedMorePlayData. Mono makes the
        // sample count unambiguous. Reject anything larger than its 10 ms array.
        if (!samples.audio_samples || samples.num_channels != 1 ||
            samples.bytes_per_sample != 2 || samples.samples_per_sec != 48000 ||
            !samples.num_samples || samples.num_samples > 480) return false;
        auto sink = track_->tryEndpoint().value;
        if (!sink) return false;
        const auto bytes = samples.num_samples * 2;
        auto frame = sink->reserve(bytes, true);
        if (!frame) return false;
        frame->bytes = bytes;
        frame->timestamp = Clock::now();
        std::memcpy(frame->data.data(), samples.audio_samples, bytes);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        for (std::size_t i = 0; i < bytes; i += 2)
            std::swap(frame->data[i], frame->data[i + 1]);
#endif
        return sink->push(std::move(frame), true);
    }
private:
    const AdapterTrack track_;
};

class VideoRx final : public rtc::VideoSinkInterface<webrtc::VideoFrame> {
public:
    VideoRx(std::shared_ptr<Track> track, std::shared_ptr<const std::atomic<bool>> enabled)
        : track_(std::move(track)), enabled_(std::move(enabled)) {}
    void OnFrame(const webrtc::VideoFrame &video) override
    {
        if (enabled_ && !enabled_->load()) return;
        const auto input = video.video_frame_buffer()->GetI420();
        const int width = video.width(), height = video.height();
        if (!input || width < 2 || height < 2 || width > 4096 || height > 2160 ||
            width % 2 || height % 2) return;
        const auto format = Format::video(unsigned(width), unsigned(height), track_->format.fps);
        track_->observeVideoFormat(format, unsigned(video.rotation()));
        auto sink = track_->tryEndpoint().value;
        if (!sink) return;
        auto output = sink->reserveVideo(format, unsigned(video.rotation()));
        if (!output) return;
        auto dst = output->data.data();
        auto plane = [&](const std::uint8_t *src, int stride, unsigned w, unsigned h) {
            for (unsigned row = 0; row < h; ++row, src += stride, dst += w)
                std::memcpy(dst, src, w);
        };
        plane(input->DataY(), input->StrideY(), format.width, format.height);
        plane(input->DataU(), input->StrideU(), format.width / 2, format.height / 2);
        plane(input->DataV(), input->StrideV(), format.width / 2, format.height / 2);
        output->bytes = format.unit;
        output->timestamp = Clock::now(); // local arrival, not a transport clock
        if (!enabled_ || enabled_->load()) sink->push(std::move(output), true);
    }
private:
    const AdapterTrack track_;
    const std::shared_ptr<const std::atomic<bool>> enabled_;
};

class WebRtcSource : public webrtc::VideoTrackSource {
public:
    explicit WebRtcSource(const std::shared_ptr<Track> &track)
        : webrtc::VideoTrackSource(false), pin_(track) {}
    rtc::VideoSourceInterface<webrtc::VideoFrame> *source() override { return &output; }
    rtc::VideoBroadcaster output;
private:
    const AdapterTrack pin_;
};

class VideoTx final : public VideoSource {
public:
    explicit VideoTx(std::shared_ptr<Track> track)
        : track_(std::move(track)), source_(new rtc::RefCountedObject<WebRtcSource>(track_)) {}
    webrtc::VideoTrackSourceInterface &interface() override { return *source_; }
    bool push() override
    {
        auto source = track_->tryEndpoint().value;
        auto frame = source ? source->pull(true) : nullptr;
        if (!frame) { if (source) source->underrun(); return false; }
        const int w = int(track_->format.width), h = int(track_->format.height);
        const auto *data = frame->data.data();
        // The engine may retain the frame after OnFrame returns. Keep its
        // existing media-budget lease until the engine drops its last reference.
        auto buffer = webrtc::WrapI420Buffer(w, h, data, w,
            data + w * h, w / 2, data + w * h * 5 / 4, w / 2, [frame] {});
        const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
            frame->timestamp.time_since_epoch()).count();
        source_->output.OnFrame(webrtc::VideoFrame::Builder()
            .set_video_frame_buffer(buffer).set_timestamp_us(timestamp).build());
        return true;
    }
private:
    const std::shared_ptr<Track> track_;
    const webrtc::scoped_refptr<WebRtcSource> source_;
};

class HeldVideoFrame final : public rtc::VideoSinkInterface<webrtc::VideoFrame> {
public:
    void OnFrame(const webrtc::VideoFrame &frame) override { buffer = frame.video_frame_buffer(); }
    webrtc::scoped_refptr<webrtc::VideoFrameBuffer> buffer;
};

class ProbeTransport final : public webrtc::AudioTransport {
public:
    int32_t RecordedDataIsAvailable(const void *p, size_t frames, size_t size,
        size_t channels, uint32_t rate, uint32_t, int32_t, uint32_t, bool,
        uint32_t &level) override
    {
        level = 0;
        if (p && frames == 480 && size == 2 && channels == 1 && rate == 48000 &&
            static_cast<const std::int16_t *>(p)[0] == 0x3333) ++captured;
        return 0;
    }
    int32_t NeedMorePlayData(size_t frames, size_t size, size_t channels, uint32_t,
        void *out, size_t &count, int64_t *, int64_t *) override
    {
        std::memset(out, 0x52, frames * size);
        count = frames * channels;
        return 0;
    }
    void PullRenderData(int, int, size_t, size_t, void *, int64_t *, int64_t *) override {}
    std::atomic<unsigned> captured{0};
};
}

struct AudioDevice::Tasks {
    using Task = tgcalls::FakeAudioDeviceModule::Task;

    Tasks()
    {
        // Create both threads before the ADM sets its recording/playout flags.
        // An exception from its scheduler after that point would strand Stop.
        try {
            for (auto &worker : workers) worker = std::thread([this] { run(); });
        } catch (...) {
            join();
            throw;
        }
    }

    ~Tasks() { join(); }

    void start(Task job)
    {
        std::lock_guard lock(mutex);
        // Pinned ADM admits one Start per direction before its matching Stop.
        auto slot = std::find_if(ready.begin(), ready.end(), [](const auto &task) { return !task; });
        if (stopping || slot == ready.end()) std::terminate();
        *slot = std::move(job);
        changed.notify_one();
    }

    void join()
    {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_all();
        for (auto &worker : workers) {
            if (worker.joinable()) worker.join();
        }
    }

private:
    void run()
    {
        for (;;) {
            Task job;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [&] { return stopping || ready[0] || ready[1]; });
                if (stopping) return;
                auto &slot = ready[0] ? ready[0] : ready[1];
                job.swap(slot);
            }
            auto next = Clock::now();
            for (;;) {
                const auto seconds = job();
                if (seconds < 0) break;
                next = std::max(next, Clock::now() - 10ms);
                next += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
                std::this_thread::sleep_until(next);
            }
        }
    }

    std::mutex mutex;
    std::condition_variable changed;
    std::array<Task, 2> ready;
    std::array<std::thread, 2> workers;
    bool stopping = false;
};

AudioDevice::AudioDevice(std::shared_ptr<Track> tx, std::shared_ptr<Track> rx)
    : tasks_(std::make_shared<Tasks>())
{
    tgcalls::FakeAudioDeviceModule::Options options;
    options.num_channels = 1;
    options.scheduler_ = [tasks = tasks_](auto job) { tasks->start(std::move(job)); };
    auto renderer = rx ? std::make_shared<Renderer>(std::move(rx)) : nullptr;
    auto recorder = tx ? std::make_shared<Recorder>(std::move(tx)) : nullptr;
    module_ = tgcalls::FakeAudioDeviceModule::Creator(std::move(renderer), std::move(recorder),
                                                      std::move(options))(nullptr);
}
AudioDevice::~AudioDevice() { stop(); }
void AudioDevice::stop()
{
    module_->StopRecording();
    module_->StopPlayout();
    tasks_->join();
    module_->RegisterAudioCallback(nullptr);
}
std::shared_ptr<VideoSource> videoSource(std::shared_ptr<Track> track)
{
    return std::make_shared<VideoTx>(std::move(track));
}
std::unique_ptr<rtc::VideoSinkInterface<webrtc::VideoFrame>> videoSink(
        std::shared_ptr<Track> track, std::shared_ptr<const std::atomic<bool>> enabled)
{
    return std::make_unique<VideoRx>(std::move(track), std::move(enabled));
}

bool nativeSmoke()
{
    const auto budget = clientBudget();
    auto make = [&](Format format, Direction direction) {
        Options options;
        options.format = format;
        options.direction = direction;
        auto track = std::make_shared<Track>(format, direction);
        if (!track->attach(std::make_shared<Endpoint>(options), budget))
            throw std::runtime_error("media: unable to prepare native smoke track");
        return track;
    };
    auto write = [](const std::shared_ptr<Track> &tx, unsigned char byte) {
        auto endpoint = tx->endpoint();
        auto frame = endpoint->reserve(tx->format.unit);
        if (!frame) return false;
        frame->bytes = frame->data.size();
        std::fill(frame->data.begin(), frame->data.end(), byte);
        return endpoint->push(std::move(frame));
    };
    auto tx = make(Format::audio(), Direction::Source), rx = make(Format::audio(), Direction::Sink);
    if (!write(tx, 0x33)) return false;
    ProbeTransport transport;
    AudioDevice audio(tx, rx);
    audio.module().RegisterAudioCallback(&transport);
    audio.module().StartRecording();
    audio.module().StartPlayout();
    const auto end = Clock::now() + 500ms;
    FramePtr received;
    while (Clock::now() < end && (!transport.captured || !received)) {
        if (!received) received = rx->endpoint()->pull();
        std::this_thread::sleep_for(2ms);
    }
    audio.stop();
    if (!transport.captured || !received || received->bytes != 960 ||
        !std::all_of(received->data.begin(), received->data.end(), [](auto x) { return x == 0x52; }))
        return false;
    const auto format = Format::video(64, 48, 30);
    auto session = std::make_shared<Session>(budget, [] {});
    auto vtx = session->add(format, Direction::Source);
    auto vrx = session->add(format, Direction::Sink);
    Options options;
    options.format = format;
    if (!vtx->attach(std::make_shared<Endpoint>(options), budget)) return false;
    options.direction = Direction::Sink;
    if (!vrx->attach(std::make_shared<Endpoint>(options), budget) || !write(vtx, 0x71)) return false;
    auto source = videoSource(vtx);
    auto sink = videoSink(vrx);
    HeldVideoFrame held;
    source->interface().AddOrUpdateSink(sink.get(), {});
    source->interface().AddOrUpdateSink(&held, {});
    const bool sent = source->push();
    source->interface().RemoveSink(sink.get());
    source->interface().RemoveSink(&held);
    auto endpoint = vtx->endpoint();
    auto frame = vrx->endpoint()->pull();
    if (!sent || !frame || frame->bytes != format.unit ||
        !std::all_of(frame->data.begin(), frame->data.end(), [](auto x) { return x == 0x71; }))
        return false;
    frame.reset();

    // Exercise decoded-frame metadata independently of the sender's nominal
    // geometry. A raw recorder must reject the change, while a callback gets
    // a new frame descriptor with the original presentation rotation.
    auto dynamic = session->add(format, Direction::Sink);
    Options callback;
    callback.format = format;
    callback.direction = Direction::Sink;
    callback.dynamic_video = true;
    auto flexible = std::make_shared<Endpoint>(callback);
    if (!dynamic->attach(flexible, budget)) return false;
    auto changing = videoSink(dynamic);
    auto picture = webrtc::VideoFrame::Builder()
        .set_video_frame_buffer(webrtc::I420Buffer::Create(96, 72))
        .set_rotation(webrtc::kVideoRotation_90).build();
    changing->OnFrame(picture);
    auto changed = flexible->pull();
    if (!changed || !changed->video_format || changed->video_format->width != 96 ||
        changed->video_format->height != 72 || changed->rotation != 90 ||
        changed->bytes != 96 * 72 * 3 / 2) return false;
    changed.reset();
    sink->OnFrame(picture);
    if (vrx->endpoint()->pull()) return false;
    if (!session->start()) return false;
    const auto limit = Clock::now() + 200ms;
    while (vrx->endpoint()->state() == State::Active && Clock::now() < limit)
        std::this_thread::sleep_for(2ms);
    if (vrx->endpoint()->error() != "incompatible_video_format") return false;
    changing.reset();
    session->stop();
    if (session->drained() || !held.buffer || endpoint->stats().bytes < format.unit) return false;
    source.reset();
    sink.reset();
    if (session->drained()) return false;
    held.buffer = nullptr;
    const auto drain_limit = Clock::now() + 200ms;
    while (!session->drained() && Clock::now() < drain_limit) std::this_thread::sleep_for(2ms);
    return endpoint->stats().bytes == 0 && session->drained();
}
}
