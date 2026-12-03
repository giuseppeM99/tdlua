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
assert(t.capabilities.media.e2e, "RTC capabilities required")

t.setLogLevel(0)
local c = t()
local calls = assert(c:media())
local now = t.media.monotonic_us
local role = setting("ROLE")
local peer = tonumber(setting("PEER_ID"))
local my_id = tonumber(setting("USER_ID"))
local dir = setting("DIR")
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
    local prior = td{_="getCurrentState"}
    assert(prior and prior._=="updates", "account preflight state unavailable")
    for _,item in ipairs(prior.updates) do
        if item._=="updateGroupCall" and item.group_call then
            local call=item.group_call
            assert(call.is_video_chat or (not call.is_joined and not call.need_rejoin),
                "existing conference participation on authorized account")
        end
    end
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
        if meter.last_audio then meter.audio_gap = math.max(meter.audio_gap,info.enqueue_us-meter.last_audio) end
        meter.last_audio = info.enqueue_us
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
            if meter.last_video then meter.video_gap = math.max(meter.video_gap,info.enqueue_us-meter.last_video) end
            meter.last_video = info.enqueue_us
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
    local before = assert(s:stats().crypto)
    local started = now()
    meter.start, meter.track, meter.quiet = started, track_id, false
    meter.luma_min, meter.luma_max = nil, nil
    meter.last_audio, meter.last_video = nil,nil
    meter.audio_gap, meter.video_gap = 0,0
    local ok, reason = pcall(await,function()
        assert(s:state().transport == "connected", "transport lost during measurement")
        return now()-started >= 3000000 and meter.good_audio-ga >= 60 and meter.good_video-gv >= 5
            and s:state().crypto_ready
    end, 25, name)
    meter.start = nil
    local ended = now()
    local stats = s:stats()
    io.stderr:write(string.format("RTC_MEDIA_WINDOW %s audio=%d good_audio=%d video=%d good_video=%d drops=%d underruns=%d contention=%d luma_min=%s luma_max=%s\n",
        name,meter.audio-a,meter.good_audio-ga,meter.video-va,meter.good_video-gv,stats.drops,stats.underruns,stats.contention,tostring(meter.luma_min),tostring(meter.luma_max)))
    if not ok then error(reason) end
    report("av",name,track_id,started,ended,meter.audio-a,meter.good_audio-ga,meter.video-va,meter.good_video-gv,meter.audio_gap,meter.video_gap)
    local after = stats.crypto
    report("crypto_window",name,started,ended,after.encrypt_ok-before.encrypt_ok,
        after.decrypt_ok-before.decrypt_ok,after.timeouts-before.timeouts,
        after.rejected-before.rejected,after.errors-before.errors,after.invalidated-before.invalidated)
end

local sessions, membership = {}, {}
c:on("updateGroupCallParticipants", function(update)
    membership[update.group_call_id] = update.participant_user_ids
end, {concurrent=false})

local function group_state(session)
    return td({_="getGroupCall",group_call_id=session:id()}, 6)
end

local function crypto(label, session)
    local stats = assert(session:stats().crypto)
    report("crypto",label,stats.available,stats.members,stats.membership_updates,
        stats.encrypt_ok,stats.decrypt_ok,stats.timeouts,stats.rejected,stats.errors,stats.invalidated,
        stats.late,stats.pending,stats.pending_bytes,stats.peak_requests,stats.peak_bytes,
        stats.p50_us,stats.p95_us,stats.p99_us,stats.max_us,stats.mean_completion_us,stats.mean_resume_us,
        stats.dispatch_count,stats.mean_dispatch_us,stats.max_dispatch_us)
    return stats
end

local function cleanup(session, label)
    local okay, problem = pcall(function()
        if not session:drained() then session:close() end
        await(function() return session:drained() end,18,"conference drain")
        local state = session:state()
        assert(state.engine_stopped and state.close_reply=="ok" and state.remote_cleanup=="confirmed",
            "conference leave not confirmed")
    end)
    local state = session:state()
    local remote, active = "unverified", false
    if session:id() > 0 then
        local observed, group = pcall(group_state,session)
        if observed and group and group._=="groupCall" and group.id==session:id()
            and group.is_joined==false and group.need_rejoin==false then
            remote, active = "left", group.is_active
        end
    end
    crypto(label,session)
    report("leave",label,session:drained(),state.engine_stopped,state.close_reply,state.remote_cleanup,remote,active,now())
    if not okay then io.stderr:write(tostring(problem),"\n") end
    return okay and remote=="left"
end

local function publish_invite(session)
    await(function() return session:state().signaling_confirmed and session:id()>0 end,25,"create conference")
    local link = await(function()
        local group=group_state(session)
        if group and group._=="groupCall" and group.id==session:id() and group.is_active and group.is_joined
            and not group.is_video_chat and not group.is_live_story and not group.is_rtmp_stream
            and type(group.invite_link)=="string" and #group.invite_link>0 then return group.invite_link end
    end,12,"conference invitation")
    local file=assert(io.open(dir.."/invite.private.tmp","wb"))
    assert(file:write(link,"\n")); file:close()
    assert(os.rename(dir.."/invite.private.tmp",dir.."/invite.private"))
    marker("invite-ready")
end

local function open(label, link)
    local opts, meter, video_sink = attachments()
    local session
    if role=="A" then session=assert(c:create_conference(opts))
    elseif label=="initial" then session=assert(calls:join_conference({ _="inputGroupCallLink",link=link },opts))
    else session=assert(c:join_conference(link,opts)) end
    sessions[#sessions+1]={session=session,label=label}
    assert(session:kind()=="e2e_conference" and session:capabilities().e2e and not session:capabilities().presentation)
    local view={ session=session,meter=meter,retired={} }
    session:onTrackAdded(function(track)
        local info=track:info()
        if info.role~="camera" or not info.participant or info.participant.kind~="user"
            or info.participant.id~=peer then return end
        assert(track:set_sink(video_sink(track:id())))
        assert(track:subscribe{quality="full"})
        view.camera=track
    end)
    session:onTrackRemoved(function(track) view.retired[track:id()]=true end)
    return view
end

local function pass_window(view,label,retired)
    local s=view.session
    if label=="initial" or role=="B" then ready(s) end
    local expected=await(function()
        local have_self,have_peer=false,false
        for _,id in ipairs(membership[s:id()] or {}) do
            local member=tonumber(id)
            if member==my_id then have_self=true end
            if member==peer then have_peer=true end
        end
        local ct=s:stats().crypto
        return s:state().crypto_ready and ct.members>=2 and have_self and have_peer
    end,25,"authenticated membership")
    assert(expected)
    local camera=await(function()
        local track=view.camera
        if track and (not retired or track:id()~=retired) and track:info().applied_subscription then return track end
    end,25,"authorized remote camera")
    local id=camera:id()
    report("member",label,id,now())
    barrier(label.."-av")
    observe(s,view.meter,label,id)
    crypto(label,s)
    barrier(label.."-done")
    return id
end

local good, problem = xpcall(function()
    setup()
    local first, link
    if role=="A" then
        first=open("initial")
        publish_invite(first.session)
    else
        wait_peer("invite-ready",35)
        local file=assert(io.open(dir.."/invite.private","rb"))
        link=assert(file:read("*l")); file:close()
        first=open("initial",link)
    end
    local old_camera=pass_window(first,"initial")
    if role=="A" then
        local before=first.session:stats().crypto.encrypt_ok
        local paused_at=now()
        uv.sleep(2000)
        local after=first.session:stats().crypto.encrypt_ok
        report("paused",now()-paused_at,before,after)
        assert(after>before,"bridge did not progress without the Lua owner")
    end
    barrier("pause-done")
    if role=="B" then
        assert(cleanup(first.session,"initial"))
        sessions[1].clean=true
        marker("left")
    else
        await(function()
            local count=first.session:stats().crypto.members
            return first.retired[old_camera] and count==1
        end,20,"retirement and authenticated membership removal")
        report("retired",old_camera,now())
    end
    barrier("rejoin")
    local within=role=="A" and first or open("rejoin",link)
    pass_window(within,"rejoin",role=="A" and old_camera or nil)
    barrier("final-leave")
    for _,entry in ipairs(sessions) do
        if not entry.clean then assert(cleanup(entry.session,"final")); entry.clean=true end
    end
end,debug.traceback)
cleaning=true
local clean=true
for _,entry in ipairs(sessions) do
    if not entry.clean then
        local okay,result=pcall(cleanup,entry.session,"abort")
        clean=clean and okay and result
    end
end
local response="unknown"
local closed, close_problem=pcall(function()
    local reply=c:close()
    if type(reply)=="userdata" then
        local future=reply
        await(function() return future:ready() end,8,"TDLib close response")
        reply=future:wait()
    end
    assert(reply and reply._=="ok")
    response="ok"
    await(function() return c:isClosed() end,12,"TDLib terminal")
end)
report("client",response,c:isClosed(),now())
signal:stop(); signal:close()
if not (good and clean and closed and not stop) then
    if problem then io.stderr:write(tostring(problem),"\n") end
    if close_problem then io.stderr:write(tostring(close_problem),"\n") end
    os.exit(1)
end
