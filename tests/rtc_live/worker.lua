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
assert(t.capabilities.media.private and t.capabilities.media.group_rtc, "RTC capabilities required")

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
    discovery = dofile(folder .. "discovery.lua")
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
        local reply_confirmed = state.close_reply == "ok" or
            (family == "private" and not entry.closer and state.close_reply == "none")
        assert(state.engine_stopped and state.remote_cleanup == "confirmed" and reply_confirmed
            and observed ~= "unverified", "session cleanup uncertain")
    end)
    local state = s:state()
    report("cleanup",entry.label,state.engine_stopped,s:drained(),state.close_reply,
        state.remote_cleanup,observed,now())
    io.stderr:write(string.format("RTC_CLEANUP %s lifecycle=%s reply=%s remote=%s observed=%s\n",
        entry.label,state.lifecycle,state.close_reply,state.remote_cleanup,observed))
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
local function observe(s, meter, name, track_id)
    local a, va, ga, gv = meter.audio, meter.video, meter.good_audio, meter.good_video
    local started = now()
    meter.start, meter.track, meter.quiet = started, track_id, false
    meter.luma_min, meter.luma_max = nil, nil
    local ok, reason = pcall(await,function()
        assert(s:state().transport == "connected", "transport lost during measurement")
        return now()-started >= 3000000 and meter.good_audio-ga >= 20 and meter.good_video-gv >= 5
    end, 25, name)
    meter.start = nil
    local stats = s:stats()
    io.stderr:write(string.format("RTC_MEDIA_WINDOW %s audio=%d good_audio=%d video=%d good_video=%d drops=%d underruns=%d contention=%d luma_min=%s luma_max=%s\n",
        name,meter.audio-a,meter.good_audio-ga,meter.video-va,meter.good_video-gv,stats.drops,stats.underruns,stats.contention,tostring(meter.luma_min),tostring(meter.luma_max)))
    if not ok then error(reason) end
    report("av",name,track_id,started,now(),meter.audio-a,meter.good_audio-ga,meter.video-va,meter.good_video-gv)
end
local function resolve_peer(account)
    -- Only the two authenticated, identity-checked workers can use these
    -- owner-only files. No phone number goes to stdout or the evaluator.
    local path = dir .. "/" .. role .. ".peer-private"
    local phone = account.phone_number
    assert(type(phone) == "string" and phone:match("^%+?%d+$"), "missing test account phone")
    local f = assert(io.open(path .. ".tmp","wb"))
    assert(f:write(phone,"\n")); f:close()
    assert(os.rename(path .. ".tmp",path))
    barrier("peer-profile")
    local contact = td{_="getUser",user_id=peer}
    if not contact or contact._ ~= "user" then
        local peer_file = assert(io.open(dir .. "/" .. other .. ".peer-private","rb"))
        local number = peer_file:read("*l"); peer_file:close()
        assert(number and number:match("^%+?%d+$"), "invalid test peer phone")
        contact = td{_="searchUserByPhoneNumber",phone_number=number,only_local=false}
    end
    barrier("peer-resolved")
    assert(os.remove(path))
    assert(contact and contact._ == "user" and contact.id == peer, "authorized peer not resolved")
    io.stderr:write("RTC_DIAGNOSTIC authorized_peer_resolved=true\n")
end

local function private(account)
    resolve_peer(account)
    local incoming
    c:on("updateCall", function(update)
        local call = update.call
        if call.user_id ~= peer then return end
        local failure = call.state.error
        io.stderr:write(string.format("RTC_DIAGNOSTIC private_update=%s outgoing=%s video=%s error_code=%s\n",
            call.state._, tostring(call.is_outgoing), tostring(call.is_video),
            failure and tostring(failure.code) or "none"))
        if call.state._ == "callStateDiscarded" then discarded[call.id] = true end
        if not call.is_outgoing and call.state._ == "callStatePending" then incoming = call.id end
    end, {concurrent=false})
    for i=1,2 do
        incoming = nil
        local label = "private-"..i
        local opts, stats, video_sink = attachments()
        opts.video.sink = video_sink()
        barrier(label.."-start")
        local outgoing = (role == "A" and i==1) or (role=="B" and i==2)
        local s
        if outgoing then s = c:call(peer, opts)
        else s = calls:accept(await(function() return incoming end, 25, "incoming private"), opts) end
        local entry = participation(s,label,role=="A")
        ready(s)
        local track = assert(s:track{kind="video",direction="rx"})
        stats.fixed_track = track:id()
        report("ready",label,track:id(),outgoing and "outgoing" or "incoming",now())
        barrier(label.."-ready")
        observe(s,stats,label,track:id())
        barrier(label.."-observed")
        assert(cleanup(entry), "private cleanup failed")
        barrier(label.."-cleaned")
    end
end
local function subscription(track, enabled, after_revision)
    return await(function()
        local info = track:info()
        if info.desired_subscription == enabled and info.applied_subscription == enabled and
            not info.subscription_pending and info.subscription_revision > after_revision then
            return info.subscription_revision
        end
    end, 12, "subscription engine acknowledgement")
end
local function group()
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
        now=now,
        trace=discovery_observer.trace,
        pump_until=pump_until,
        request=function(query,deadline)
            local future = c:execute(query)
            if pump_until(deadline,function() return future:ready() end) then return future:wait() end
        end
    },chat_id,discovery_observer)
    assert(group_id, "bounded group discovery did not confirm an eligible local call")
    barrier("group-preflight")
    if discovery_observer.latest ~= nil then
        assert(discovery_observer.latest == group_id, "observed group reference changed before join")
    end
    local function enter(label)
        local opts, stats, video_sink = attachments()
        local s = calls:join_video_chat(group_id, opts)
        local entry = participation(s,label,true)
        local camera, retired = nil, {}
        s:onTrackAdded(function(track)
            local info = track:info()
            if info.role=="camera" and info.participant and info.participant.kind=="user"
                and info.participant.id == peer then
                camera = track
                assert(camera:set_sink(video_sink(camera:id())))
                assert(camera:subscribe{quality="full"})
            end
        end)
        s:onTrackRemoved(function(track) retired[track:id()] = true end)
        ready(s)
        return s, stats, function() return camera end, retired, entry
    end
    local s, stats, current, retired, entry = enter("group-first")
    local old = await(current, 20, "peer camera")
    local initial = subscription(old, true, 0)
    report("ready","group-first",old:id(),"joined",now())
    barrier("group-first-ready")
    observe(s,stats,"group-first",old:id())
    barrier("group-first-observed")

    assert(old:unsubscribe())
    local dropped = subscription(old, false, initial)
    local settled = now() + 500000
    await(function() return now() >= settled end, 2, "DROP settle")
    local start, count = now(), stats.video
    stats.start, stats.track, stats.quiet = start, old:id(), true
    await(function() return now() >= start+1000000 end, 2, "DROP measurement")
    stats.start = nil
    report("drop",old:id(),dropped,start,now(),stats.video-count)
    assert(stats.video==count,"video delivered after acknowledged DROP")
    assert(old:subscribe{quality="full"})
    local added = subscription(old, true, dropped)
    report("add",old:id(),added,now())
    observe(s,stats,"group-add",old:id())
    barrier("group-rejoin-start")

    local first_id = old:id()
    if role=="B" then
        assert(cleanup(entry), "group leave before rejoin failed")
        wait_peer("group-old-camera-retired")
        s, stats, current, retired, entry = enter("group-rejoin")
    else
        await(function() return retired[first_id] end, 20, "retired camera")
        report("retired",first_id,now())
        marker("group-old-camera-retired")
    end
    local camera = await(function()
        local track = current()
        if track and (role=="B" or track:id() ~= first_id) then return track end
    end, 35, "camera after rejoin")
    await(function()
        local state=s:state()
        assert(state.lifecycle ~= "failed" and state.lifecycle ~= "closed", "RTC failed after rejoin")
        return state.ready and state.transport == "connected" and state.lifecycle == "active"
    end, 35, "RTC transport after rejoin")
    subscription(camera,true,0)
    report("ready","group-rejoin",camera:id(),role=="B" and "rejoined" or "stayed",now())
    barrier("group-rejoin-ready")
    observe(s,stats,"group-rejoin",camera:id())
    barrier("group-final-observed")
    assert(cleanup(entry), "final group leave failed")
end

local good, problem = xpcall(function()
    local account = setup()
    if family=="private" then private(account) else group() end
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
