# Audio and video

Use a media-enabled build and a configured TDLib client. Ordinary TDLib requests
retain their original arguments and results. The coordinated helpers belong to
the context returned by client:media(). A core-only build reports that the
media context is unavailable.

| Operation | Entry point |
| --- | --- |
| Outgoing private call | calls:call(user_id, options) |
| Accept an incoming private call | calls:accept(call_id, options) |
| Association before private RTC starts | calls:attach("private", call_id, options) |
| Join an existing Group RTC chat or unified Broadcast | calls:join_video_chat(group_call_id, options) |
| Start or join an E2E conference | calls:create_conference(options), calls:join_conference(input, options) |
| Send a presentation in Group RTC | session:start_presentation { source = video_source } |
| Stop the presentation alone | session:stop_presentation() |

Use session:ready() to await transport startup, session:state() and
session:transport() for current state, and session:capabilities() for
available operations. A completed TDLib request does not yet indicate RTC
connectivity. A ready transport may still have no incoming frames. An
application decides when to answer and which tracks to receive.

Set audio and video entries in the helper options. Each may carry a source
or a sink. Create them with media.source.audio, media.source.video,
media.sink.audio or media.sink.video. Use file, fifo or callback explicitly.
Options are passed as tables. Audio is raw signed 16-bit PCM, 48 kHz mono.
Raw video uses I420 with per-frame dimensions, planes and strides. Check the
format metadata attached to each callback. A file sink has a fixed layout.
File and FIFO data are handled natively. Endpoints are exclusive and
single-use after successful attachment. Create a fresh endpoint for a
replacement.

TX callbacks return a binary string, nil with "wait", or nil with "eof". RX
callbacks receive the binary string and metadata. Yield through the supported
managed execution context. Avoid blocking the owner thread. Playback and
recording use different backpressure policies. Live media can drop queued
frames. Sequential TX waits for capacity, while a recording reports overflow
instead of silently treating a loss as a successful write.

Enumerate session:tracks() and listen to onTrackAdded/onTrackRemoved to handle
changes. Attach callbacks to the selected track using track:set_sink().
Call subscribe or unsubscribe separately for remote RTC video. Desired,
applied and observed values describe different stages. A track can be
subscribed before any frame is observed. Retired handles remain terminal;
track discovery reports a new handle for a new incarnation.

Broadcast unified is receive-only and exposes composite content. It cannot
identify the video or audio of each participant in the composite. Broadcast
requires an external RTMP/RTMPS publisher. Administrators obtain publishing
credentials via the usual TDLib operations and should keep them out of command
lines or logs. For RTMPS use a publisher that validates the certificate chain
and hostname. Split Broadcast, live stories and transitions between transport
modes are outside the supported profile. Presentation is video-only; E2E
conferences do not support presentation.

Close the session before closing the client. A session can be logically
closed while work is still in flight. Inspect session:state() and
session:drained() to distinguish local stop, local reclamation and remote
cleanup. A viewer leaving does not end a livestream for other users.

A minimal receive helper is available in examples/media/broadcast.lua. Pass an
authenticated client, that client's local group call ID and audio/video
callbacks. Continue to drive the existing scheduler while awaiting readiness
and while callbacks run. The caller owns authentication, discovery and the
session lifetime.
