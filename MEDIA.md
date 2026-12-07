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

## Operational limits and recovery

| Resource | Current limit and behavior |
| --- | --- |
| Group media mappings | Up to 128 retained participant mappings, with at most 320 active or pending identities while video updates are queued. Untracked audio-only observations beyond the admission budget are omitted from the native mapping and counted; public TDLib updates are still delivered. Reaching this mapping limit alone does not close the call. A new unmuted audio source, camera, or presentation can replace a muted listener without a camera or presentation, even when the listener retains a nonzero audio SSRC. `session:state().topology_dropped` counts mapping admissions lost or evicted, and `topology_overflow` signals degradation. Existing active mappings stay retained. |
| Conference membership | At most 256 crypto members. Excess membership invalidates the usable membership set and media crypto fails closed. |
| E2E crypto | Up to 12 requests and 2 MiB in flight, with a 256 KiB frame limit and 12 ms waiter deadline. Timeout drops the frame. Transport credit remains charged until settlement. |
| Broadcast | Up to three requests and about 3 MiB reserved, with a 1 MiB segment limit. A segment deadline is eight seconds. Repeated invalid results or deadline failure terminate the local Broadcast participation. |
| Internal routing | Up to 192 queued updates and commands per media route, plus separate bounded completion and timed-work accounting. A rejected participant update schedules an explicit failure and leave for the affected participation, if the timed-work lane has room. Otherwise critical queue overflow invalidates the route, affecting the client's media sessions. |
| Client close | `client:close()` blocks the Lua owner while it attempts orderly media cleanup; that cleanup wait has a two-second deadline. Completion of local close and remote cleanup remain separately observable. |

A Broadcast failure uses the bounded deadline queue if the ordinary work
queue is saturated. If neither queue can admit the failure notification, the
client media route is invalidated. A transport-terminal route failure affects
all sessions on that route. These cases are separate from an ordinary failure
of one participant or sink. Consult the session state and error fields and
perform reconciliation when remote cleanup is uncertain.

`client:poll()` without a timeout waits for an update. `client:poll(timeout)`
and `client:poll(callback, timeout)` accept a finite non-negative timeout in
seconds. The behavior of an untimed poll matches the earlier core API.

Use `track:info()` for track identity, role, direction and format.
`track:set_source()` and `track:set_sink()` are the attachment setters;
`track:source()` and `track:sink()` retrieve the current attachments. Use
`object:on(event, callback)` and `object:off(event)` for event registration.
The named event methods share the same slots. `tdlua.media.monotonic_us()`
returns a local monotonic clock reading in microseconds for measuring elapsed
time, and is not a transport or media timestamp.
