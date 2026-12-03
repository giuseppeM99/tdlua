// SPDX-License-Identifier: BSD-3-Clause
// Standalone sanitizer entry point for the injected controller fixture.
// Abort if a test accidentally tries to instantiate an upstream engine.
#include "tdlua/media/rtc_engine.h"
#include <cstdlib>
#include <exception>
#include <iostream>

namespace tdlua::media {
Protocol privateProtocol() { std::abort(); }
std::unique_ptr<RtcEngine> startPrivate(const CallSnapshot &, const RtcTracks &, RtcCallbacks) { std::abort(); }
std::unique_ptr<RtcEngine> prepareGroup(const RtcTracks &, RtcCallbacks, bool, std::shared_ptr<BroadcastSource>) { std::abort(); }
std::unique_ptr<RtcEngine> prepareConference(const RtcTracks &, RtcCallbacks, bool, CryptoTransform) { std::abort(); }
std::unique_ptr<RtcEngine> preparePresentation(const std::shared_ptr<Track> &, RtcCallbacks) { std::abort(); }
bool rtcControlledSmoke();
}

int main()
{
    try {
        if (!tdlua::media::rtcControlledSmoke()) return 1;
        std::cout << "PASS controlled RTC actor and teardown\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
