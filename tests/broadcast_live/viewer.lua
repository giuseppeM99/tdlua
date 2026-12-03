-- SPDX-License-Identifier: BSD-3-Clause
local function env(key)
    local value = assert(os.getenv(key), "authorized configuration required")
    return value
end
assert(env("I6_AUTHORIZED")=="operator-approved", "explicitly authorized runner required")
local load = assert(package.loadlib(env("TDLUA_I6_MODULE"), "luaopen_tdlua"))
local t = load()
local abi = assert(_VERSION:match("Lua (%d+%.%d+)"))
assert(t.backend == env("TDLUA_I6_BACKEND"))
assert(abi == (t.backend=="json" and "5.2" or "5.3") and t.capabilities.media.broadcast)
local uv = require("luv")
local c, session, id
local stoppage, cleaning = false, false
local signal = uv.new_signal()
signal:start("sigterm",function() stoppage=true end)
local now = t.media.monotonic_us
local origin = now()
local result = {pass=false, backend=t.backend, abi=abi, sha256=env("TDLUA_I6_SHA")}
local function await(fn, seconds, stage)
    local limit=now()+seconds*1000000
    repeat
        uv.run("nowait")
        assert(not stoppage or cleaning, "interrupted")
        local value=fn()
        if value then return value end
        c:receive(.025)
    until now()>=limit
    error("deadline: "..stage)
end
local function td(request)
    local f=c:execute(request)
    await(function() return f:ready() end,8,request._)
    return f:wait()
end
local function mark(path)
    local f=assert(io.open(path..".tmp","wb"))
    assert(f:write("ok\n")); f:close()
    assert(os.rename(path..".tmp",path))
end
local function exists(path)
    local file=io.open(path,"rb")
    if not file then return false end
    file:close()
    return true
end
local function expected(object, kind)
    assert(object and object._==kind, "TDLib reply expected "..kind)
    return object
end
local function account_setup(chat)
    local candidate
    c:on("updateChatVideoChat",function(update)
        if update.chat_id==chat and update.video_chat then candidate=update.video_chat.group_call_id end
    end,{concurrent=false})
    expected(td{_="setTdlibParameters",database_directory=env("I6_DB"),api_id=tonumber(env("C14_API_ID")),
        api_hash=env("C14_API_HASH"),system_language_code="en",device_model="TDLua Broadcast review",
        application_version=t.version,use_message_database=false,use_secret_chats=false},"ok")
    await(function()
        local state=td{_="getAuthorizationState"}._
        assert(state=="authorizationStateWaitTdlibParameters" or state=="authorizationStateReady",
            "preauthorized test client required")
        return state=="authorizationStateReady"
    end,10,"authorization")
    assert(expected(td{_="getMe"},"user").id==tonumber(env("I6_USER")), "viewer identity does not match")
    assert(expected(td{_="getOption",name="version"},"optionValueString").value==t.tdlib_version)
    local function get_chat()
        for _=1,5 do
            local view=td{_="getChat",chat_id=chat}
            if view and view._=="chat" then return view end
            td{_="loadChats",limit=100}
        end
        error("authorized chat unavailable")
    end
    local view=get_chat()
    assert(view.id==chat and view.type._=="chatTypeSupergroup","unexpected test chat")
    expected(td{_="getSupergroupFullInfo",supergroup_id=view.type.supergroup_id},"supergroupFullInfo")
    view=get_chat()
    assert(view.id==chat and view.video_chat.group_call_id==0 and
        view.video_chat.has_participants==false,"existing video chat visible to viewer")
    mark(env("I6_READY"))
    await(function() return exists(env("I6_CREATED")) end,25,"owned stream creation")
    local probe=0
    return await(function()
        local local_id=candidate
        if not local_id or local_id==0 then
            if now()<probe then return end
            probe=now()+500000
            local_id=get_chat().video_chat.group_call_id
        end
        if not local_id or local_id==0 then return end
        local group=td{_="getGroupCall",group_call_id=local_id}
        if group and group._=="groupCall" and group.id==local_id and group.title==env("I6_TITLE")
            and group.is_active and group.is_video_chat and group.is_rtmp_stream and not group.is_joined
            and not group.need_rejoin then return local_id end
    end,28,"viewer local livestream reference")
end
local audio, video = {total=0, matched=0,gap=0}, {total=0,matched=0,gap=0}
local sin1, cos1, sin5, cos5 = {},{},{},{}
for i=0,479 do
    local phase=2*math.pi*i/48000
    sin1[i],cos1[i],sin5[i],cos5[i]=math.sin(1000*phase),math.cos(1000*phase),math.sin(500*phase),math.cos(500*phase)
end
local function record(channel, matches, info)
    channel.total=channel.total+1
    if not matches then return end
    local stamp=info.enqueue_us
    if channel.last_us then channel.gap=math.max(channel.gap,stamp-channel.last_us) end
    channel.last_us=stamp
    channel.first_us=channel.first_us or stamp
    channel.matched=channel.matched+1
end
local function audio_frame(pcm,info)
    if #pcm~=960 or info.format.sample_rate~=48000 or info.format.channels~=1 then return end
    local re,im,re5,im5=0,0,0,0
    for i=0,479 do
        local low,high=pcm:byte(2*i+1,2*i+2)
        local val=low+high*256
        if val>=32768 then val=val-65536 end
        re,im=re+val*cos1[i],im+val*sin1[i]
        re5,im5=re5+val*cos5[i],im5+val*sin5[i]
    end
    record(audio,re*re+im*im>math.max(10000*480*480,40*(re5*re5+im5*im5)),info)
end
local function video_frame(data,info)
    local w,h=info.format.width,info.format.height
    local v=data:byte(w*h*5/4+math.floor(h/4)*w/2+math.floor(w/4)+1)
    record(video,v and v>195,info)
    video.width,video.height=w,h
end
local function verify()
    t.setLogLevel(0)
    c=t()
    local calls=assert(c:media())
    id=account_setup(tonumber(env("I6_CHAT")))
    session=calls:join_video_chat(id,{
        audio={sink=t.media.sink.audio{callback=audio_frame}},
        video={sink=t.media.sink.video{callback=video_frame}},
    })
    local future=session:ready()
    await(function()
        local state=session:state()
        assert(state.lifecycle~="closed" and state.lifecycle~="failed", state.error and state.error.message or "join failed")
        return state.signaling_confirmed and state.effective_mode=="broadcast_unified"
    end,18,"Broadcast join")
    local state=session:state()
    result.joined_ms=(now()-origin)/1000
    result.requested_mode=state.requested_mode
    result.mode=state.effective_mode
    result.negotiated_mode=state.negotiated_mode
    result.pre_ingest_segments=session:stats().broadcast.segments
    assert(result.pre_ingest_segments==0 and not state.ready,"media before publishing")
    mark(env("I6_READY"):gsub("viewer%-ready$","viewer-awaiting"))
    local function inspect_edge()
        local raw=td{_="getGroupCallStreams",group_call_id=id}
        local probe={kind=raw and raw._ or "missing", count=0, unified=false, channel_one=0, epoch_edge=false}
        for _, stream in ipairs(raw and raw.streams or {}) do
            probe.count=probe.count+1
            if stream.channel_id==1 then
                probe.channel_one=probe.channel_one+1
                local edge=tonumber(stream.time_offset)
                probe.unified=probe.unified or edge>0
                probe.epoch_edge=probe.epoch_edge or edge>2147483647
            end
        end
        result.edge_probe=probe
    end
    local diagnostic_at=now()+12000000
    await(function()
        if future:ready() then return true end
        if not result.edge_probe and now()>=diagnostic_at then inspect_edge() end
    end,28,"first usable segment")
    assert(future:wait()==true and session:state().ready,"Broadcast readiness failed")
    if not result.edge_probe then inspect_edge() end
    local baseline=session:stats().broadcast.segments
    uv.sleep(2500)
    result.without_lua=session:stats().broadcast.segments-baseline
    await(function()
        assert(session:state().lifecycle=="active","Broadcast terminated during observation")
        return audio.matched>=300 and video.matched>=75 and
            video.last_us-video.first_us>=3000000 and audio.last_us-audio.first_us>=3000000
    end,28,"recognized Broadcast audio and video")
    local track=assert(session:track{kind="video",role="unified",direction="rx"})
    assert(not track:info().participant and #session:tracks()==2 and session:capabilities().broadcast)
    audio.first_ms=(audio.first_us-origin)/1000
    video.first_ms=(video.first_us-origin)/1000
    result.audio,result.video=audio,video
    result.broadcast=session:stats().broadcast
    result.pass=result.without_lua>0 and result.broadcast.segments>=3
end
local ok,problem=xpcall(verify,debug.traceback)
if not ok then io.stderr:write(tostring(problem),"\n") end
cleaning=true
local cleaned,failed=pcall(function()
    if not session then return end
    local start=now()
    session:close()
    await(function() return session:drained() end,18,"Broadcast drain")
    local state=session:state()
    result.drain_ms=(now()-start)/1000
    result.final=state.close_reply
    result.stopped=state.engine_stopped
    result.broadcast_after=session:stats().broadcast
    result.pending=result.broadcast_after and result.broadcast_after.pending or 0
    local group=expected(td{_="getGroupCall",group_call_id=id},"groupCall")
    result.left=state.remote_cleanup=="confirmed" and group.id==id and group.is_active
        and not group.is_joined and not group.need_rejoin
end)
if not cleaned then io.stderr:write(tostring(failed),"\n") end
local closed=pcall(function()
    if not c then return end
    local response=c:close()
    if type(response)=="userdata" then
        local future=response
        await(function() return future:ready() end,8,"close completion")
        response=future:wait()
    end
    expected(response,"ok")
    await(function() return c:isClosed() end,10,"TDLib terminal")
end)
result.client_closed=closed and c and c:isClosed() or false
result.pass=not not (ok and result.pass and cleaned and result.left and result.final=="ok"
    and result.stopped and result.pending==0 and result.client_closed and not stoppage)
local function json(value)
    if type(value)=="table" then
        local fields={}
        for key,item in pairs(value) do fields[#fields+1]=json(key)..":"..json(item) end
        table.sort(fields)
        return "{"..table.concat(fields,",").."}"
    end
    if type(value)=="string" then
        assert(value:match("^[%w%.%_%-]+$"))
        return '"'..value..'"'
    end
    return tostring(value)
end
io.write(json(result),"\n"); io.flush()
signal:stop(); signal:close()
os.exit(result.pass and 0 or 1)
