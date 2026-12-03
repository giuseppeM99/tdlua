-- SPDX-License-Identifier: BSD-3-Clause
-- The caller owns an authenticated client and its existing pump.
-- call_id is the local TDLib group_call_id obtained by this client.
local tdlua = require("tdlua")

return function(client, call_id, on_audio, on_video)
    local calls = assert(client:media())
    return calls:join_video_chat(call_id, {
        audio = {sink = tdlua.media.sink.audio {callback = on_audio}},
        video = {sink = tdlua.media.sink.video {callback = on_video}},
    })
end
