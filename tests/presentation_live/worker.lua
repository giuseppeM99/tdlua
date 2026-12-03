-- SPDX-License-Identifier: BSD-3-Clause
assert(os.getenv("TDLUA_RTC_LIVE_AUTHORIZED") == "operator-approved", "offline process cannot start Telegram")
local uv = require("luv")
local function setting(name)
    local value = os.getenv("RTC_" .. name)
    assert(value, "missing live configuration")
    return value
end
local load_tdlua = assert(package.loadlib(setting("MODULE"), "luaopen_tdlua"))
local t = load_tdlua()
package.loaded.tdlua = t
local function report(event, ...)
    local args = {...}
    for i, value in ipairs(args) do
        args[i] = type(value) == "number" and string.format("%.0f", value) or tostring(value)
    end
    io.write("RTC_EVIDENCE ", event, " ", table.concat(args, " "), "\n"); io.flush()
end
local abi = assert(_VERSION:match("Lua (%d+%.%d+)"))
report("module", t.backend, abi, t.version, t.tdlib_version)
assert(t.backend == setting("BACKEND") and abi == setting("ABI"), "loaded backend or Lua ABI differs")
assert(t.capabilities.media.presentation and t.capabilities.media.group_rtc, "RTC capabilities required")

t.setLogLevel(0)
local c = t()
local calls = assert(c:media())
local now = t.media.monotonic_us
local role = setting("ROLE")
local peer = tonumber(setting("PEER_ID"))
local my_id = tonumber(setting("USER_ID"))
local dir = setting("DIR")
local family = setting("FAMILY")
local group_id
local discovery, discovery_observer, chat_id
if family == "group" then
    local folder = assert(arg[0]:match("^(.*[/])"))
    discovery = dofile(folder .. "../rtc_live/discovery.lua")
    chat_id = tonumber(setting("CHAT_ID"))
    assert(chat_id and chat_id < 0 and chat_id % 1 == 0 and -chat_id < 9007199254740992,
        "invalid authorized group chat ID")
    local started = now()
    local function trace(event, result)
        io.write(string.format("RTC_DISCOVERY %d %s %s\n", now()-started, event, result))
        io.flush()
    end
    discovery_observer = discovery.observe(chat_id, trace)
    discovery_observer.trace = trace
    c:on("updateChatVideoChat",discovery_observer.update,{concurrent=false})
end
local stop, cleaning = false, false
local signal = uv.new_signal()
signal:start("sigterm", function() stop = true end)
local function await(predicate, duration, name)
    local limit = now() + duration * 1000000
    repeat
        uv.run("nowait")
        if stop and not cleaning then error("interrupted") end
        local value = predicate()
        if value then return value end
        c:receive(0.025)
    until now() >= limit
    error("deadline: " .. name)
end
local function marker(name)
    local path = dir .. "/" .. role .. "." .. name
    local f = assert(io.open(path .. ".tmp", "wb"))
    assert(f:write("ok\n")); f:close()
    assert(os.rename(path .. ".tmp", path))
end
local other = role == "A" and "B" or "A"
local function wait_peer(name, duration)
    await(function()
        local f = io.open(dir .. "/" .. other .. "." .. name, "rb")
        if f then f:close(); return true end
    end, duration or 25, name)
end
local function barrier(name)
    marker(name)
    wait_peer(name)
end
local function td(request, duration)
    local future = c:execute(request)
    await(function() return future:ready() end, duration or 10, request._)
    return future:wait()
end
local function ready(s)
    local future = s:ready()
    await(function()
        local state = s:state()
        if state.lifecycle == "failed" or state.lifecycle == "closed" then
            io.stderr:write(string.format("RTC_DIAGNOSTIC lifecycle=%s transport=%s id_present=%s signaling=%s remote=%s error=%s\n",
                state.lifecycle, state.transport, tostring(state.id ~= 0), tostring(state.signaling_confirmed),
                state.remote_cleanup, state.error and state.error.message or "none"))
            error("RTC startup failed")
        end
        return future:ready() and state.transport == "connected" and state.lifecycle == "active"
    end, 35, "RTC readiness")
    assert(future:wait() == true, "RTC setup failed")
end

local sessions, discarded = {}, {}
local function participation(s, label, closer)
    local entry = {session=s, label=label, closer=closer}
    sessions[#sessions+1] = entry
    return entry
end
local function group_state()
    local state = td({_="getGroupCall", group_call_id=group_id}, 5)
    assert(state and state._ == "groupCall" and state.id == group_id, "group state unavailable")
    return state
end
local function cleanup(entry)
    if entry.verified then return true end
    local s = entry.session
    local observed = "unverified"
    local ok, problem = pcall(function()
        if not s:drained() then
            if entry.closer or cleaning then s:close() end
            await(function() return s:drained() end, 12, "session drain")
        end
        local state = s:state()
        if family == "group" then
            -- Read the joined state from this client's TDLib after the leave.
            local limit = now() + 7000000
            repeat
                local group = group_state()
                if group.is_active == true and group.is_joined == false and group.need_rejoin == false then
                    observed = "group_left_active"
                    break
                end
                c:receive(0.10)
            until now() >= limit
        elseif discarded[s:id()] then
            observed = "private_discarded"
        else
            await(function() return discarded[s:id()] end, 6, "TDLib private terminal update")
            observed = "private_discarded"
        end
        local expected = entry.closer and "ok" or "none"
        assert(state.engine_stopped and state.remote_cleanup == "confirmed" and state.close_reply == expected
            and observed ~= "unverified", "session cleanup uncertain")
    end)
    local state = s:state()
    report("cleanup",entry.label,state.engine_stopped,s:drained(),state.close_reply,
        state.remote_cleanup,observed,now())
    if not ok then io.stderr:write(tostring(problem), "\n") end
    entry.verified = ok
    return ok
end

local function setup()
    local state = td{_="getAuthorizationState"}
    assert(state and state._ == "authorizationStateWaitTdlibParameters", "fresh TDLib client required")
    local auth
    c:on("updateAuthorizationState",function(update) auth = update.authorization_state._ end,
        {concurrent=false})
    local answer = td{_="setTdlibParameters",
        database_directory = setting("DB"), api_id = tonumber(setting("API_ID")),
        api_hash = setting("API_HASH"), database_encryption_key = setting("DB_KEY"),
        use_message_database = true, use_secret_chats = false,
        system_language_code = "en", device_model = "TDLua RTC review",
        application_version = t.version, system_version = "Linux"}
    assert(answer and answer._ == "ok", "TDLib parameters rejected")
    state = td{_="getAuthorizationState"}
    assert(state, "TDLib authorization state unavailable")
    if state._ ~= "authorizationStateReady" then
        await(function()
            assert(not auth or auth == "authorizationStateWaitTdlibParameters" or
                auth == "authorizationStateReady", "preauthorized database required")
            return auth == "authorizationStateReady"
        end, 12, "TDLib state ready")
    end
    c:off("updateAuthorizationState")
    local version = td{_="getOption",name="version"}
    assert(version and version._ == "optionValueString", "TDLib version unavailable")
    report("runtime",version.value)
    assert(version.value == t.tdlib_version, "TDLib runtime version differs")
    local account = td{_="getMe"}
    assert(account and account.id == my_id, "unexpected account")
    barrier("authenticated")
    return account
end

local own_hz = role == "A" and 440 or 660
local remote_hz = role == "A" and 660 or 440
local own_luma = role == "A" and 48 or 196
local remote_luma = role == "A" and 196 or 48
local function power(data, hz)
    local re, im = 0, 0
    local angular = 2*math.pi*hz/48000
    for i=1,#data,2 do
        local lo, hi = data:byte(i,i+1)
        local v = lo+256*hi
        if v>=32768 then v=v-65536 end
        local theta=(i-1)/2*angular
        re=re+v*math.cos(theta)
        im=im+v*math.sin(theta)
    end
    return re*re+im*im
end
local function attachments()
    local sample = 0
    local meter = {audio=0, video=0, good_audio=0, good_video=0}
    local frame = string.rep(string.char(own_luma), 640*360) .. string.rep(string.char(128), 640*360/2)
    local format = {width=640,height=360,fps=30}
    local function pcm(request)
        local bytes = {}
        for i=1,request.frames do
            local v=math.floor(8000*math.sin(sample*2*math.pi*own_hz/48000))
            sample=sample+1
            if v<0 then v=v+65536 end
            bytes[i]=string.char(v%256,math.floor(v/256))
        end
        return table.concat(bytes)
    end
    local function audio(data, info)
        if not meter.start or info.enqueue_us < meter.start then return end
        meter.audio = meter.audio + 1
        local observed = power(data, remote_hz)
        if observed > (10 * #data)^2 and observed > 2 * power(data, own_hz) then
            meter.good_audio = meter.good_audio + 1
        end
    end
    local function video_sink(track_id)
        return t.media.sink.video{callback=function(data, info)
            local id = track_id or meter.fixed_track
            if not meter.start or not id or id ~= meter.track then return end
            -- During DROP, include any delayed delivery after the settle interval.
            if not meter.quiet and info.enqueue_us < meter.start then return end
            meter.video = meter.video + 1
            local width, height = info.format.width, info.format.height
            local mid = data:byte(math.floor(width*height/2))
            if mid then
                meter.luma_min = math.min(meter.luma_min or mid,mid)
                meter.luma_max = math.max(meter.luma_max or mid,mid)
            end
            if mid and math.abs(mid-remote_luma) < 24 then meter.good_video = meter.good_video + 1 end
        end}
    end
    local opts = {
        audio={source=t.media.source.audio{callback=pcm},sink=t.media.sink.audio{callback=audio}},
        video={source=t.media.source.video{format=format,callback=function()return frame end}}
    }
    return opts, meter, video_sink
end
local function observe(s, meter, name, track_id, extra)
    local a, va, ga, gv = meter.audio, meter.video, meter.good_audio, meter.good_video
    local started = now()
    meter.start, meter.track, meter.quiet = started, track_id, false
    meter.luma_min, meter.luma_max = nil, nil
    local ok, reason = pcall(await,function()
        assert(s:state().transport == "connected", "transport lost during measurement")
        return meter.good_audio-ga >= 20 and meter.good_video-gv >= 5 and (not extra or extra())
    end, 25, name)
    meter.start = nil
    local stats = s:stats()
    io.stderr:write(string.format("RTC_MEDIA_WINDOW %s audio=%d good_audio=%d video=%d good_video=%d drops=%d underruns=%d contention=%d luma_min=%s luma_max=%s\n",
        name,meter.audio-a,meter.good_audio-ga,meter.video-va,meter.good_video-gv,stats.drops,stats.underruns,stats.contention,tostring(meter.luma_min),tostring(meter.luma_max)))
    if not ok then error(reason) end
    report("av",name,track_id,started,now(),meter.audio-a,meter.good_audio-ga,meter.video-va,meter.good_video-gv)
end
local function discover_group()
    local function pump_until(deadline, finished)
        repeat
            uv.run("nowait")
            if stop then error("interrupted") end
            if finished and finished() then return true end
            local left = deadline - now()
            if left <= 0 then return false end
            c:receive(math.min(left / 1000000, 0.025))
        until false
    end
    group_id = discovery.discover({
        now=now, trace=discovery_observer.trace, pump_until=pump_until,
        request=function(query,deadline)
            local future = c:execute(query)
            if pump_until(deadline, function() return future:ready() end) then return future:wait() end
        end
    },chat_id,discovery_observer)
    assert(group_id, "discovery could not verify the authorized group call")
    barrier("group-preflight")
    if discovery_observer.latest ~= nil then
        assert(discovery_observer.latest == group_id, "group reference changed before join")
    end
end

local function screen_source(luma)
    local frame = string.rep(string.char(luma), 640*360) .. string.rep(string.char(128), 640*360/2)
    return t.media.source.video{format={width=640,height=360,fps=30},callback=function()return frame end}
end

local function await_future(future, label)
    await(function() return future:ready() end, 45, label)
    local result = future:wait()
    if type(result) == "table" and result._ == "error" then
        error(label .. ": " .. tostring(result.message))
    end
    assert(result == true, label .. " did not return success")
end

local function subscription(track, enabled, after)
    return await(function()
        local info = track:info()
        if info.desired_subscription == enabled and info.applied_subscription == enabled and
            not info.subscription_pending and info.subscription_revision > after then
            return info.subscription_revision
        end
    end, 12, "applied track subscription")
end

local function group()
    discover_group()
    local opts, meter, video_sink = attachments()
    local s = calls:join_video_chat(group_id, opts)
    local entry = participation(s, "group-first", true)
    local camera, screen, retired = nil, nil, {}
    local expected, screen_id, screen_start = 0, nil, nil
    local screen_frames, screen_good = 0, 0
    s:onTrackAdded(function(track)
        local info = track:info()
        if not info.participant or info.participant.kind ~= "user" or info.participant.id ~= peer then return end
        if info.role == "camera" then
            camera = track
            assert(track:set_sink(video_sink(track:id())))
        elseif info.role == "presentation" and role == "B" then
            screen = track
            local id = track:id()
            assert(track:set_sink(t.media.sink.video{callback=function(data, info)
                if not screen_start or info.enqueue_us < screen_start or id ~= screen_id then return end
                screen_frames = screen_frames + 1
                local y = data:byte(math.floor(info.format.width * info.format.height/2))
                if y and math.abs(y - expected) < 9 then screen_good = screen_good + 1 end
            end}))
        else return end
        assert(track:subscribe{quality="full"})
    end)
    s:onTrackRemoved(function(track) retired[track:id()] = true end)
    ready(s)
    await(function() return camera ~= nil end, 20, "camera")
    local camera_id = camera:id()
    subscription(camera,true,0)
    report("ready","group-first",camera_id,"joined",now())
    barrier("base")
    observe(s,meter,"group-first",camera_id)
    barrier("base-av")

    local function receive_screen(pattern, label)
        assert(screen and screen:id() == screen_id, "presentation track changed")
        expected, screen_start = pattern, now()
        local old_good, old_frames = screen_good, screen_frames
        observe(s,meter,"group-add",camera_id,function() return screen_good >= old_good + 5 end)
        screen_start = nil
        report("i4-screen",label,screen_id,screen_good-old_good,screen_frames-old_frames,now())
        assert(camera:id() == camera_id and camera:info().applied_subscription)
    end

    local first
    if role == "A" then
        local future = s:start_presentation{source=screen_source(108)}
        report("i4-start-request","first",now())
        await_future(future,"start presentation")
        local state=s:presentation_state()
        assert(state.signaling_confirmed and state.transport=="connected")
        local local_track=assert(s:track{kind="video",role="presentation",direction="tx"})
        first=local_track:id()
        report("i4-start","first",first,now())
    else
        local selected=await(function() return screen end,35,"remote presentation")
        first=selected:id()
        screen_id=first
        assert(first~=camera_id)
        subscription(selected,true,0)
    end
    barrier("first-ready")
    if role == "B" then receive_screen(108,"first")
    else observe(s,meter,"group-add",camera_id) end
    barrier("first-av")
    if role == "B" then
        local before=screen:info().subscription_revision
        assert(screen:unsubscribe())
        local dropped=subscription(screen,false,before)
        local settle=now()+500000
        await(function() return now()>=settle end,2,"presentation DROP settle")
        local before_frames=screen_frames
        screen_start=now()
        local quiet=screen_start
        observe(s,meter,"group-add",camera_id)
        await(function() return now()>=quiet+1000000 end,3,"presentation DROP")
        screen_start=nil
        assert(screen_frames==before_frames,"presentation delivered after DROP")
        report("i4-drop",first,dropped,0,now())
        assert(screen:subscribe{quality="full"})
        local added=subscription(screen,true,dropped)
        report("i4-add",first,added,now())
        receive_screen(108,"added")
    end
    barrier("subscriptions")
    if role == "A" then
        local current=assert(s:track{role="presentation",direction="tx"})
        assert(current:id()==first)
        assert(current:set_source(screen_source(128)))
        report("i4-replace",first,now())
    end
    barrier("replaced")
    if role == "B" then receive_screen(128,"replaced") end
    barrier("replaced-av")

    if role == "A" then
        await_future(s:stop_presentation(),"stop presentation")
        local state=s:presentation_state()
        assert(state.lifecycle=="closed" and state.engine_stopped and not state.uncertain)
        report("i4-stop",first,now())
    else
        await(function() return retired[first] end,20,"presentation retirement")
        report("i4-retired",first,now())
        assert(camera:id()==camera_id and not retired[camera_id])
    end
    barrier("first-stopped")
    observe(s,meter,"group-after-stop",camera_id)
    barrier("main-after-stop")

    local second
    if role == "A" then
        await_future(s:start_presentation{source=screen_source(148)},"restart presentation")
        second=assert(s:track{role="presentation",direction="tx"}):id()
        assert(second~=first)
        report("i4-start","restart",second,now())
    else
        local selected=await(function() return screen and screen:id()~=first and screen end,
            35,"new presentation incarnation")
        second=selected:id()
        screen_id=second
        subscription(selected,true,0)
    end
    barrier("restart-ready")
    if role == "B" then receive_screen(148,"restart")
    else observe(s,meter,"group-add",camera_id) end
    barrier("restart-av")
    if role=="A" then
        assert(cleanup(entry), "parent close with active presentation failed")
        local state=s:presentation_state()
        assert(state.lifecycle=="closed" and state.engine_stopped and not state.uncertain)
        report("i4-parent-stop",second,now())
    else
        await(function() return retired[second] end,20,"presentation removal on parent leave")
        report("i4-retired",second,now())
        assert(cleanup(entry), "viewer leave failed")
    end
end
local good, problem = xpcall(function()
    setup()
    group()
end, debug.traceback)
cleaning = true
local clean = true
for _, entry in ipairs(sessions) do
    if not entry.verified and not cleanup(entry) then clean = false end
end
local response = "unknown"
local closed, close_problem = pcall(function()
    local reply = c:close()
    if type(reply) == "userdata" then
        local future = reply
        await(function() return future:ready() end, 8, "TDLib close response")
        reply = future:wait()
    end
    response = reply and reply._ == "ok" and "ok" or "error"
    await(function() return c:isClosed() end, 8, "TDLib client terminal")
    assert(response == "ok", "TDLib close rejected")
end)
report("client",response,c:isClosed(),now())
signal:stop(); signal:close()
if not (good and clean and closed and not stop) then
    if problem then io.stderr:write(tostring(problem), "\n") end
    if close_problem then io.stderr:write(tostring(close_problem), "\n") end
    os.exit(1)
end
