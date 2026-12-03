// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "tdlua/media/runtime.h"
#include "api/media_stream_interface.h"
#include "api/video/video_sink_interface.h"
#include "modules/audio_device/include/audio_device.h"

namespace tdlua::media {
// Construct on the engine control thread. Stop its streams before release.
// Callback data belongs to Track/Endpoint and never refers to a Lua object.
class AudioDevice final {
public:
    AudioDevice(std::shared_ptr<Track> tx, std::shared_ptr<Track> rx);
    ~AudioDevice();
    AudioDevice(const AudioDevice &) = delete;
    AudioDevice &operator=(const AudioDevice &) = delete;
    webrtc::AudioDeviceModule &module() { return *module_; }
    void stop();
private:
    struct Tasks;
    std::shared_ptr<Tasks> tasks_;
    webrtc::scoped_refptr<webrtc::AudioDeviceModule> module_;
};

struct VideoSource {
    virtual ~VideoSource() = default;
    virtual webrtc::VideoTrackSourceInterface &interface() = 0;
    virtual bool push() = 0;
};
std::shared_ptr<VideoSource> videoSource(std::shared_ptr<Track> track);
std::unique_ptr<rtc::VideoSinkInterface<webrtc::VideoFrame>> videoSink(std::shared_ptr<Track> track,
          std::shared_ptr<const std::atomic<bool>> enabled = {});
}
