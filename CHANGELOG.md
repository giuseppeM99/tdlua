<!-- Copyright (c) 2018-2026 Giuseppe Marino -->
<!-- SPDX-License-Identifier: BSD-3-Clause -->

# Changelog
## 0.7.0 (candidate)

- Optional Private RTC, Group RTC, presentation, E2E conferencing and unified Broadcast reception.
- Common media resources and callback integration for JSON and native backends.
- Linux x86_64 release profile with a pinned FFmpeg decoder SDK.
- Raw TDLib calls and core-only builds remain available.


## 0.6.4

### Handler update retention

TDLua 0.6.4 is a fix release; TDLib stays at 1.8.71
(`f10611ee1f03f91ddae8185483a1ccfd3d664668`).

- `on(type, callback)` now retains unsolicited updates of registered types even
  while no `receive`, `poll` or `loop` call is active, when another demand (for
  example a pending managed request, another client's call, or a readiness
  lease) keeps the shared worker reading. Such an update could previously be
  dropped before the next driving call, including `updateAuthorizationState`.
  The change is limited to registered types: unregistered unsolicited updates
  still follow the existing inactive-client policy, and `on()` still creates no
  transport demand or generic retention.
- `off(type)` stops the interest for later updates only. Retention is
  linearized at the publication decision: an envelope whose type is already
  known is retained when `on(type)` lands before that decision, while an update
  that was already discarded is never replayed. An envelope whose
  classification was skipped because no handler existed is not retained by a
  later registration. Retention stays per client and per type, and the
  destructive handler-only `loop()` prefilter is unchanged.

## 0.6.3

### Future composition and synchronous fast path

- `execute(request)` keeps returning a Future, as in 0.6.2, and the dynamic
  helpers do the same. A request TDLib can answer synchronously now completes
  inside the call, so its Future is already terminal and the observable
  completion order can differ; the response is unchanged.
  `execute(request):wait()` settles both the locally completed and the
  submitted path.
- A request may contain whole Futures and `tdlua.ref(future, path)` field
  projections. Terminal dependencies are materialized inline; pending
  dependencies are snapshotted and submitted exactly once.
- A managed request is classified before execution: only requests TDLib
  declares synchronous reach `executeSync`. The classifier is generated from
  the pinned TDLib sources for both backends, checked at configure time against
  the generator output, and never maintained by hand. Asynchronous requests
  are never probed, and a marker on a classified-synchronous request is a
  local classifier error, never a retry. A missing synchronous answer is a
  local error and is never retried.
- `execute(request, timeout)`, `execute(request, false)`, `execute(request,
  true)` and `executeSync(request)` keep their existing return conventions.
- Fire-and-forget with pending dependencies, Task-as-value, cycles,
  `__index`, cross-client dependencies and a missing projection field are
  rejected explicitly.

### LuaJIT error messages

- The outer binding boundary now rethrows a foreign unwind from `lua_error()`
  instead of replacing its message with `tdlua: unknown C++ exception`.
  Binding and TDLib errors on LuaJIT keep their original text; only unknown
  C++ exceptions use the generic message.

### TDLib 1.8.71

- The `td` submodule moves from 1.8.70 (`23383aef…`) to 1.8.71
  (`f10611ee1f03f91ddae8185483a1ccfd3d664668`). The module version string is
  `0.6.3-1.8.71`; `tdlua.tdlib_version` reports `1.8.71`.
- TDLib removes `getUpgradedGiftWithdrawalUrl` and `withdrawUpgradedGift`,
  adds required arguments to `getForumTopics` and `searchGiftsForResale`,
  changes the return type of
  `replyToCallbackQueryWithEphemeralMessage`, and renames `export_date` to
  `mint_date`, `minimum_price` to `min_price`, and page-block `text` to
  `blocks`. The synchronous-request implementation and the two
  synchronous-unavailable markers are unchanged.

## 0.6.2

### Completion observers

- Added `Future:on_complete(callback)` and `Task:on_complete(callback)`. They
  return a token and schedule the callback exactly once, on the owner thread and
  inside a scheduler tick, after the handle becomes terminal.
- A registration on an already-terminal handle is deferred to a later turn, so a
  callback never recurses into `on_complete`. Registering another observer from
  inside a callback is allowed and delivered on a later tick.
- Dropping the token does not cancel the observer; `token:cancel()` returns
  `true` only while the callback has not started.
- A Lua error raised by a callback does not unwind the tick. It is recorded and
  raised by the next public call that drains the scheduler, and an adapter
  reports it and stops instead of dropping it.
- Added `tdlua.capabilities.on_complete` to the module.

### Copas completion notifications

- `tdlua_eventloop.copas_bridge` now uses `Future:on_complete()` and
  `Task:on_complete()` when the binding exposes
  `tdlua.capabilities.on_complete`. The observer only signals readiness and
  wakes the Copas coroutine; the waiter coroutine reads the result with
  `wait()` after `ready()` returned true.
- The bridge no longer scans notify waiters in `bridge:poll()`. Polling remains
  for `await_poll()`, for `completion = false`, and for bindings without the
  capability.
- A waiter cancelled or timed out on a pending request releases its token and
  handle. A terminal result is observed and discarded. A later unobserved Task
  failure follows the existing core policy.
- `Bridge.new()` accepts `completion`, `on_watch`, `timer_module`,
  `wake_retry_limit` and `wake_retry_delay`. Wakeup failures retry with
  `copas.timer`; after the limit the bridge sets `wake_fatal` and the adapter
  stops with an error.
- The Copas adapter chains and restores the bridge `on_watch` hook during
  teardown.

### Completion readiness

- A completion registered on an already-terminal managed handle is now *work*
  for the owner: `readiness:has_work()` stays true while it is queued, and the
  registration rings the owner doorbell. An event-loop adapter that was already
  parked (luv, cqueues) takes a turn and delivers the callback without an
  application `kick()`.
- The delivery stays deferred and non-reentrant: a callback that registers a
  new observer is delivered on a later tick, and the level state keeps the host
  from parking while it is pending.
- Cancelling a deferred observer leaves no periodic wake and no spin; the next
  turn drains it and the adapter returns to sleep. Until that turn,
  `has_work()` still reports the cancelled entry as work, so a host does not
  park before the queue is drained.
- The readiness C ABI is unchanged: `tdlua_readiness_has_work` keeps its
  mailbox-only meaning. The managed completion level is exposed on the Lua
  readiness surface used by the event-loop adapters.
- The level is per VM, not per client: work that belongs to another client of
  the same VM keeps the owner-wide level true. A driver that pumps one client
  keeps its bounded `retry_delay` retry (10 ms) until every relevant client is
  drained. No universal CPU cost is claimed.

### MSVC registration failure

- The `on_complete` registration failure path is split in two phases (R12). The
  frame that calls `lua_error` no longer owns a scheduler lease, an observer or
  a token, so the MSVC `/EHsc` cleanup funclet cannot destroy objects the frame
  no longer owns during a Lua `longjmp`. The Windows-portable diagnostic probe
  covers the same property with a longjmp-capable hook.

### Packaging and repository layout

- All LuaRocks specifications moved to `rockspecs/`; the build and release
  workflows reference the new paths. No packaged artifact, dependency or module
  changed.
- Added `rockspecs/tdlua_eventloop-0.6.2-1.rockspec` for the v0.6.2 source
  archive. The optional rock keeps its `tdlua >= 0.6.0` dependency, its six
  modules and the 0.6.1 bridge surface.
- Refreshed the rockspec descriptions: the LuaJIT rock no longer claims the 0.4
  managed API, and the core description names the completion observers.
- The release payload now includes the Lua 5.1 JSON module: eleven Linux
  x86_64 modules, twenty-four checksums and twenty-five payload files. There is
  no Lua 5.1 native module.
- TDLib is unchanged at 1.8.70; the module version string is `0.6.2-1.8.70`.

## 0.6.1

### Optional Copas adapter

- Added `tdlua_eventloop.copas`, a pure-Lua optional adapter that drives one
  Copas coroutine over the existing readiness surface. Copas and LuaSocket are
  loaded only inside `Copas.new()`; the core module and the luv/cqueues
  adapters never load them.
- Standalone mode (`adapter:run()`) and host-managed mode
  (`adapter:start()`/`adapter:step()`) are both supported, with
  `kick()`, `stop()`, `is_running()`, `is_stopped()` and `stats()`.
- `on_stop(reason, detail, adapter)` runs exactly once; `on_stall(state,
  adapter)` reports a non-fatal episode once and is contained in the stats.
- `max_park` and `hard_fallback` bound one park and the unreliable-descriptor
  retry.
- Windows is rejected before Copas is loaded. luv remains the Windows adapter.
- Added `tdlua_eventloop.copas_socket`, a private socket-like proxy that never
  closes or duplicates the owner descriptor.

### Copas coroutine bridge

- Added `tdlua_eventloop.copas_bridge`, which owns waiters rather than TDLib
  requests: `waiter()`, `waiter:callback()`, `poll()`, `await_handle()`,
  `await_poll()`, `destroy()`, and the single-use waiter lifecycle
  (`complete`, `fail`, `cancel`, `is_done`, `wait`).
- Completion is exactly-once and preserves multiple values and `nil`. A
  terminal waiter drops its coroutine reference.
- TDLua never resumes a Copas coroutine. Calling `Future:wait()` or
  `Task:wait()` on a pending handle from a Copas coroutine is an unsupported
  ownership violation; use the bridge.
- `waiter:cancel()` cancels the host wait only, not the TDLib request.

### Driver and platform

- Added the additive `driver:clear()` method, which drains the owner doorbell
  without consuming an update or closing the descriptor.
- TDLib moves from 1.8.68 to 1.8.70 (commit
  `23383aef218a3123f02b744bfa91bde21056a814`); the module version string is
  `0.6.1-1.8.70`.
- The core C++, the readiness C ABI revision 1, the backends, the managed
  `Future`/`Task` API and the luv/cqueues adapters are unchanged.

### Tests

- Added pinned Copas interoperability coverage: 56 rows and 2,070 assertions
  across Lua 5.1–5.5 and LuaJIT with the JIT on and off, including real TDLib
  workers, negative ownership cases and package staging.

## 0.6.0

### Host event-loop readiness

- Added a host-facing readiness layer for external event loops. It observes
  work without becoming a second consumer: updates are still delivered by the
  existing `receive`, `poll`, `loop` and managed API on the Lua owner thread.
- Persistent **watch demand** keeps the TDLib worker reading while no Lua call
  is blocked. Watch demand is separate from consumer interest and does not by
  itself retain unsolicited updates.
- Readiness is tracked per Lua VM through the owner generation. After
  `forget`, detach or `lua_close` the view reports the empty state without
  dereferencing a dead Lua state.
- Added a POSIX doorbell (`eventfd`, `socketpair` or pipe) and a Windows
  `SOCKET` doorbell. The doorbell is a coalesced notification, not a counter;
  the mailbox remains the source of truth.
- Added an owner-local deadline: the minimum scheduler deadline across the
  VM's clients, with `+inf` when no waiter has a deadline and `0` when one has
  already expired. No timer thread is added; the host uses the value as its own
  loop timeout.
- `clear` must be followed by a `has_work` re-check before parking. The
  readiness layer never consumes envelopes and never calls Lua from the
  worker.

### Lua readiness userdata

- Added `client:readiness([bool | {generic = boolean}])`, a minimal
  owner-thread userdata for pure-Lua event-loop adapters. It exposes `fd`,
  `socket`, `has_work`, `clear`, `next_deadline`, `reliable`, `valid` and
  `close`; it adds no event-loop dependency, no Lua queue and no second
  mailbox consumer.
- The handle acquires a persistent watch plus subscription interest on
  creation. `generic = true` (default) retains unsolicited updates;
  `generic = false` is handler-only. `close()` and `__gc` release both,
  idempotently; the owner descriptor is never closed by the handle.
- `has_work()` is owner-wide across every client of the VM. The POSIX `fd` and
  the Windows `SOCKET` are exposed without unsafe narrowing; the
  `clear()`/`has_work()` recheck protocol and the relative
  `next_deadline()` are part of the userdata contract.
- The userdata validates its payload by type, size and a 64-bit magic before
  any dereference, so a metatable attached to a foreign userdata with
  `debug.setmetatable` is rejected. The metatable is per handle and is not
  stored in the Lua registry. `debug.setmetatable(r, {})` can still strip a
  genuine handle's methods and `__gc`; the handle's C++ allocation then leaks
  for the process lifetime. Owner detach clears that owner's watch demand (the
  shared worker stops only with the last owner) but does not reclaim that
  allocation. Do not expose `debug` to untrusted Lua.
- The API is additive: `receive`, `poll`, `loop`, `on` and the managed
  Future/Task API keep their v0.5.1 behavior.

### Host readiness C ABI

- Added the opaque C ABI `tdlua_readiness_*`, revision **1**, as the supported
  external host surface. It exposes 16 functions with an opaque `uint64_t`
  handle, explicit thread rules, status codes and a version query.
- The ABI covers acquire/release, enable/disable, watch state, level-triggered
  work observation, owner deadline, POSIX descriptor / Windows `SOCKET`,
  transport reliability, doorbell clear, wait, and the captured client/owner
  identifiers.
- Handles are registry ids, not pointers: stale and double release are
  rejected without touching freed memory. Release does not cancel an in-flight
  wait; detach wakes it.
- The standalone header
  `include/tdlua/host/readiness_c.h` is installed with the module. The symbols
  live in the module: there is no separate library and no new runtime
  dependency.
- The C ABI does not add a Lua API of its own and does not change the behavior
  of `receive`, `poll`, `loop`, `on`, the managed Future/Task API or the
  `SchedulerCore`; the separate `client:readiness()` userdata is described
  above.

### Subscriptions and buffering

- Added subscription interest, separate from traditional consumer interest.
  It applies only when the client has no traditional consumer; otherwise the
  traditional retention policy wins.
- Subscription-retained updates use the existing bounded ticket policy
  (capacity 1024, TTL 120 seconds, drop-oldest) with separate
  `dropped_subscription_overflow` and `dropped_subscription_expired` metrics.
  The ticket count is not a total memory cap.
- Handler-only subscriptions retain only registered handler types. The
  `setHandlerRegistered` path is refcounted and delivers raw updates without a
  Lua callback.
- The traditional `receive`/`poll`/`loop`/`on` retention and the v0.5.1
  behavior are unchanged when no readiness subscription is active.

### Backends, runtimes and packaging

- JSON and native backends expose the same readiness contract.
- Supported Lua runtimes remain Lua 5.1–5.5 and LuaJIT 2.1. Stock Lua 5.1
  uses Managed Explicit; Lua 5.2–5.5 and LuaJIT use Full Managed.
- The C ABI is built and installed for both backends. Production modules export
  the 16 `tdlua_readiness_*` symbols plus `luaopen_tdlua` and no test-only
  hooks.
- The release source package assembles the pinned `td` and `base64`
  submodules; the TDLib pin is unchanged (`1.8.68`).
- Linux x86_64 prebuilt modules require the distribution Lua shared-library
  SONAMEs: `liblua5.2.so.0`, `liblua5.3.so.0`, `liblua5.4.so.0` and
  `libluajit-5.1.so.2`. The Lua 5.5 modules statically link Lua 5.5.0 and ship
  its notice in `third-party/Lua-5.5.txt`. These are prebuilt-binary requirements,
  not a promise of binary portability across distributions; incompatible
  distributions build from source.

### Adapters and experimental integrations

- The libuv integration is a proof of concept, verified on Linux with a
  deterministic test source. It is not an official multi-platform adapter and
  is not a production dependency.
- `tdlua_eventloop.cqueues` is the official optional pure-Lua adapter. It uses
  the public `client:readiness()` and `receive(0)` APIs, is POSIX-only, and is
  runtime-validated on Lua 5.4. It does not require the older C ABI bridge.
- The earlier C ABI cqueues experiment, which needed an undistributed bridge,
  is a separate component and is not part of the optional package.
- The real-TDLib C ABI host test is an opt-in validation test that uses no
  Telegram credentials. It is not a supported example or a benchmark.
- `luv` and `cqueues` are optional third-party runtimes; the core module does
  not depend on either.

### Performance and accepted limits

- The watch-only worker timeout remains **100 ms**. The D2 benchmark measured
  idle CPU and empty TDLib calls; its synthetic injection latency is an upper
  bound of the test source, **not** Telegram end-to-end latency.
- Real Telegram latency, throughput, fairness and buffering under load were
  not measured; no authorized session was available.
- One active poller per owner. Two pollers on the same descriptor are not
  supported.
- Platform binary packages do not ship headers; the source package and a
  LuaRocks install do.
- TSan is not run on the TDLib-linked C ABI test (TDLib is not instrumented by
  project rule). The allocation-failure path of the ABI uses a deterministic
  test hook rather than a global OOM.

## 0.5.0

### Threaded receive and lifecycle

- TDLib receive runs on one C++ worker per backend runtime. The worker stores
  owned responses and updates in per-client FIFO mailboxes; Lua callbacks and
  coroutine work remain on the owning Lua thread.
- Runtime lifecycle now coordinates worker stop/join, client ownership,
  terminal receiver failures and cleanup accounting.
- `on(type, callback[, opts])` and `loop(callback[, opts])` default to
  cooperative concurrent callbacks. Set `concurrent = false` to serialize one
  registration. Lua callbacks still run only on their VM's owner thread.
- The receiver/backend generic buffer keeps up to 1024 pending event tickets
  per client for 120 seconds and drops the oldest eligible ticket at capacity.
  Managed responses, lifecycle events and updates already assigned to handlers
  are outside this buffer policy. The ticket count is not a total memory cap.
- `receive(0)` and `poll(0)` no longer query TDLib directly. They inspect work
  already available to the client; `poll(0)` can still process local managed
  work. A TDLib result not yet collected by the worker may appear on a later
  call.

### Backend and binding changes

- JSON and native use the same receiver and managed pump control flow where
  their contracts match. Payload conversion, JSON correlation, native
  `object_ptr` ownership, and documented buffering differences remain specific
  to each backend.
- Numeric `client:execute(request, timeout)` now uses managed Future routing and
  timeout semantics. It may yield in a coroutine; after timeout, the eventual
  response is consumed by the managed router instead of becoming visible through
  raw `receive()`. The stock Lua 5.1 main-thread form uses the synchronous
  SchedulerCore wait path. `receive(timeout)` continues past such transient
  responses using the remaining time to its original monotonic deadline; it
  neither returns the transient response nor restarts the timeout.
  `executeSync()` remains unchanged.
- Dispatcher request registration is separate from sending the request to
  TDLib. Existing Future, Task, callback and coroutine contracts remain in
  place. Full Managed Future and Task handles can be iterated as response
  tables through the supported iteration metamethods; stock Lua 5.1 requires
  explicit `:wait()` before built-in iteration.
- `client:close()` and `client:destroy()` now submit the matching TDLib
  request. `isClosed()` becomes true after TDLib's terminal authorization
  update, not when the request is sent. Garbage collection remains a separate
  internal cleanup path. The legacy `save()` and `clearBuffer()` methods and
  the `tdlua.json` update-buffer persistence have been removed. Generic events
  follow the v0.5.0 capacity and expiry policy; TDLib's own database and file
  storage are unaffected.
- `send(request)`, `request(request)` and `request(request, nil)` expose raw
  responses to generic consumers. `request(request, callback, context)` keeps
  its legacy managed callback and request-ID result. `await(request)` keeps
  cooperative managed waiting, and `execute(request, true)` is raw while
  `execute(request)` returns a managed Future.
- Client and userdata construction now roll back partial registrations when C++
  or Lua allocation fails.

### Compatibility and limits

- The threaded build currently supports Linux x86_64/glibc with an ELF loader
  that honors `NODELETE`. Dynamic unloading is unsupported.
- Stock Lua 5.1.5 uses Managed Explicit. Lua 5.2 through 5.5 and LuaJIT 2.1
  use Full Managed. The local validation matrix passed both backends on all
  six profiles; other platforms remain unverified.
- TDLib upstream findings and `CleanupIncomplete` limits remain unresolved.
  The v0.5.0 work does not claim to resolve them.
- Handler queues and suspended Lua tasks have no global count or memory limit.
  A slow serial handler or a callback that blocks the owner thread can delay
  Lua-side progress while the receiver continues to collect eligible traffic.

## 0.4

TDLua 0.4 introduces the Full Managed API while preserving the low-level
`send`/`receive` transport API. Managed calls submit eagerly and synchronize
through Futures and Tasks, allowing independent TDLib requests to overlap
without requiring parallel Lua execution.

### Managed API

- Dynamic helpers such as `client:getMe()` and `client:execute(request)` return eager
  Futures. Use `future:wait()` or access a response field to resolve one;
  `future:ready()` reports whether it has completed.
- This replaces the implicit blocking behavior of the corresponding 0.3 forms.
  Use `client:getMe(false)` or `client:execute(request, false)` for an explicit
  managed wait, and `true` where the raw-send control is required.
- Callback forms return Tasks. Task results, multiple return values, failures,
  and abandoned callback errors remain observable through `task:wait()` and the
  owning client's scheduler.
- `client:await(request)` cooperatively suspends a coroutine until its response
  arrives. Pending Future field access uses the same cooperative wait in a
  yieldable coroutine.
- `client:poll()` waits for one unsolicited update, while
  `client:poll(callback)` starts a one-shot callback Task. Both accept an optional
  timeout in seconds, including zero for nonblocking progress. `client:loop(callback)`
  provides a continuous managed driver with concurrent callback support and
  graceful stop when the loop callback returns `false`.
- Update handlers remain available through `client:on()` and the corresponding
  `client.onUpdate...` properties. Managed driving routes responses, updates,
  callbacks, and coroutine waiters consistently across both backends.

### Compatibility and packaging

- Raw `send`, `receive`, and fire-and-forget execution remain available. Use
  `receive(timeout)` when the host must periodically regain Lua control;
  `poll()` and `loop()` are blocking managed drivers and do not cancel the
  underlying TDLib request when a wait times out.
- The Full Managed API supports Lua 5.2, 5.3, 5.4, 5.5, and LuaJIT 2.1 with
  both JSON and native backends. Stock Lua 5.1.5 supports Managed Explicit with the documented VM yield restrictions.
- LuaJIT uses the same public Future, Task, callback, and driver API through a
  cached continuation adapter. The module must first be loaded on the LuaJIT
  main thread with its `jit` library available.
- Added standard and LuaJIT-specific LuaRocks packages, explicit CMake runtime
  selection, and regression coverage for LuaJIT with JIT enabled and disabled.

### Legacy migration

- `request(req, callback, ctx)` is deprecated but retained with its ID return,
  context identity and callback-error behavior. `request(req)` and
  `request(req, nil)` now restore raw `send(req)` semantics without creating a
  managed handle. Prefer `send()` and `execute()`.
- `await(req)` keeps its coroutine request-submission contract. Request IDs
  are not accepted in place of requests.

### Reliability

- `receive(0)` checks only objects already available in the client and never
  waits for the TDLib receiver. An update not yet routed may appear on a later
  call.
- Raw objects acquired before a scheduler error survive for the next receive,
  marked as dispatched to prevent duplicate callback/event delivery.
- Poll selection uses one monotonic deadline across managed routing and
  cross-client work. Zero timeout does not sleep. Callback execution remains
  cooperative and can exceed the I/O waiting budget.
- Scheduler indexes are thread-local so independent Lua VMs on different
  threads do not race. Concurrent access to one VM remains unsupported.
- Protected Lua checkpoints let the interpreter process its SIGINT hook
  between main-thread poll/loop iterations. Coroutine drivers can still defer
  the first interrupt. Repeated interrupts and long user callbacks
  remain subject to the interpreter's normal behavior.

- Hardened Future/Task lifetime, client close, cross-client scheduling, and
  coroutine resumption paths.
- External coroutines resumed by TDLua now discard final return values after
  completion, so `coroutine.status()` correctly reports `dead` and a later
  resume is rejected as expected. Use a managed Task when return values must be
  observed through `Task:wait()`.
- Unobserved callback failures are reported once by the owning client, while
  teardown-only failures remain available on retained Task handles.
- Added coverage for managed continuations, cache collection, allocator/error
  unwinding, backend parity, and native codec behavior.

## 0.3

TDLua keeps the legacy `send`, `receive`, `execute`, and dynamic helper APIs while adding asynchronous request handling.

- The native TDLib backend is now the default published backend. By avoiding the JSON conversion layer, it may reduce request and response conversion overhead.
- Use `client:await(request)` inside a coroutine. `receive()` and `poll()` resume waiting coroutines when responses arrive.
- Register update handlers with `client:on("updateType", callback)` or with the matching property, such as `client.onUpdateNewMessage`.
- Dynamic helpers accept callbacks without blocking the caller, for example `client:getMe(callback)` and `client:getChat(params, callback, context)`. The context stays local to Lua and is passed back to the callback.
- Responses expose their TDLua request identity through `_request_id`.
- `executeSync(request)` calls TDLib's synchronous execute path. `_execute` remains available as a legacy alias.

User-controlled `@extra` has been removed from the Lua request API. TDLua now keeps request identity private and exposes it as the read-only `_request_id` field on responses. Code that used `@extra` to match raw responses should keep the ID returned by `send()` or fire-and-forget `execute(request, true)`:

```lua
local request_id = client:send({_ = "getMe"})
local response

repeat
    response = client:receive(1.0)
until response and response._request_id == request_id
```

Code that used `@extra` to carry callback data should pass that data as the third argument to a dynamic helper. The callback receives it as its second argument:

```lua
client:getMe(function(result, context)
    print(context.origin, result.first_name)
end, {origin = "startup"})
```

For example, code that previously attached an application value to `@extra`:

```lua
client:send({
    _ = "getChat",
    chat_id = chat_id,
    ["@extra"] = {origin = "startup"}
})
```

can use a callback context instead:

```lua
client:getChat({chat_id = chat_id}, function(result, context)
    print(context.origin, result.title)
end, {origin = "startup"})
```

Existing blocking calls continue to work:

```lua
local me = client:getMe()
local result = client:execute({_ = "getMe"})
client:send({_ = "getAuthorizationState"})
local event = client:receive(1.0)
```
