-- SPDX-License-Identifier: BSD-3-Clause
package.cpath = assert(arg[1]) .. "/?.so;" .. package.cpath
local t = require("tdlua")
t.setLogLevel(0)
local c = t()
local expect = assert(arg[2])
local supported = t.capabilities.media
assert(supported.broadcast == (expect == "enabled"))
assert(supported.e2e == (expect == "enabled"))
assert(supported.presentation == (expect == "enabled"))
assert(supported.private == (expect == "enabled") and supported.group_rtc == (expect == "enabled"))
if expect == "disabled" then
    assert(not supported.available and not t.media)
    local ctx, err = c:media()
    assert(ctx == nil and err == "media_disabled")
    assert(c:executeSync{_="getOption",name="version"}.value == "1.8.71")
    print("PASS core-disabled capability and raw TDLib")
    return
end
assert(supported.available and t.media._native_smoke(), "pinned ADM and WebRTC video boundary")
local source, sink = t.media.source, t.media.sink
local ctx = assert(c:media())
local paths = {}
local function tmp()
    local name = os.tmpname()
    paths[#paths + 1] = name
    os.remove(name)
    return name
end
local function write(file, data)
    local f = assert(io.open(file, "wb"))
    assert(f:write(data)); f:close()
end
local function read(file)
    local f = io.open(file, "rb")
    if not f then return "" end
    local bytes = f:read("*a")
    f:close()
    return bytes
end
local function untilReady(condition, diagnostic, iterations)
    for i = 1, iterations or 200 do
        if condition() then return end
        c:receive(0.01)
    end
    assert(condition(), diagnostic)
end
local function close(s)
    s:close()
    s:close()
    untilReady(function() return s:drained() end, "session drain")
    assert(s:state() == "closed" and #s:tracks() == 0)
    for i = 1, 3 do c:receive(0.01) end
end
local function session(typ, fmt)
    local s = assert(ctx:_local_session())
    local tx, rx = s:_add_pair(typ, fmt)
    return s, tx, rx
end

do
    local payload = string.rep("\1\2", 480 * 12 + 19)
    local input, output = tmp(), tmp()
    write(input, payload)
    local s, tx, rx = session("audio")
    local producer = source.audio{file=input,buffering={mode="fixed",duration_ms=80,capacity=10}}
    local consumer = sink.audio{file=output}
    local added, removed, eof, state, format = 0, 0, 0, nil, nil
    s:on("state", function() error("superseded callback") end)
    s:onState(function(v) state = v end)
    s:onTrackAdded(function(track) assert(track:info().direction); added=added+1 end)
    s:on("track_removed", function(_) removed=removed+1 end)
    producer:onEof(function(value) assert(value == "eof"); eof=eof+1 end)
    tx:onFormat(function(info) format=info end)
    assert(tx:set_source(producer) and rx:set_sink(consumer))
    assert(eof==0 and added==0 and state==nil)
    assert(s:_start())
    untilReady(function() return #read(output)==#payload and added==2 and eof==1 end, "PCM file/eof")
    assert(read(output)==payload)
    assert(format.sample_rate==48000 and format.byte_order=="little" and state=="active")
    assert(producer:stats().target==8 and producer:stats().drops==0 and producer:stats().partial>0)
    close(s)
    assert(removed==2 and state=="closed")
    local terminal=0
    s:onState(function(value) assert(value=="closed"); terminal=terminal+1 end)
    assert(terminal==0)
    untilReady(function() return terminal==1 end, "late terminal replay")
    s:off("state"); s:off("state")
    -- Check the regular-file mode with a created output, independent of umask.
    local modes = io.popen("stat -c '%a' " .. output)
    assert(modes:read("*l") == "600"); modes:close()
end

do
    local s, tx, rx = session("audio")
    local f, release = ctx:_gate()
    local received, entered, returned = {}, 0, false
    local old = source.audio{callback=function()
        entered=entered+1
        assert(f:wait(2)=="release")
        returned=true
        return string.rep("x",960)
    end}
    local bad = source.video{format={width=32,height=32},callback=function() return nil,"eof" end}
    local n = 0
    local good = source.audio{callback=function()
        n=n+1
        if n==1 then return nil,"wait" end
        if n==4 then return nil,"eof" end
        return string.rep("y", n==2 and 100 or 960)
    end}
    local sf, sr = ctx:_gate()
    local out = sink.audio{callback=function(data,info)
        assert(type(info.timestamp_us)=="number" and info.frames*2==#data)
        received[#received+1] = data
        assert(sf:wait(2)=="rx")
    end}
    assert(tx:set_source(old) and rx:set_sink(out))
    assert(s:_start())
    untilReady(function() return entered==1 end, "suspended TX")
    assert(not pcall(tx.set_source,tx,bad) and bad:state()=="idle")
    assert(tx:set_source(good) and old:state()=="closed")
    assert(not pcall(tx.set_source,tx,old))
    untilReady(function() return #received==1 and n>=3 end, "suspended RX and successor TX")
    assert(out:stats().callback_pending and old:stats().callback_pending)
    assert(release("release") and sr("rx"))
    untilReady(function() return #received==2 and returned and good:state()=="eof" end,
               "late result rejected and normal continuation")
    assert(received[1]==string.rep("y",100) and received[2]==string.rep("y",960))
    assert(entered==1 and old:stats().accepted==0 and good:stats().partial==1)
    close(s)
end

do
    local fmt = {width=64,height=48,fps=29}
    local payload = string.rep("p",64*48*3/2)
    local s, tx, rx = session("video", fmt)
    local sent, received, snapshot = 0, 0, nil
    local a = source.video{format=fmt,callback=function(request)
        assert(request.format.planes[3].offset==3840 and request.format.planes[2].stride==32)
        sent=sent+1
        if sent==5 then return nil,"eof" end
        return payload
    end}
    local b = sink.video{format=fmt,callback=function(data,info)
        assert(data==payload and info.sequence==received+1)
        received=received+1
        if not snapshot then snapshot=info end
    end}
    assert(tx:set_source(a) and rx:set_sink(b) and s:_start())
    untilReady(function() return received==4 end, "video frames")
    assert(snapshot.sequence==1 and snapshot.format.fps==29)
    close(s)
end

do
    local empty, looped = tmp(), tmp()
    write(empty, ""); write(looped, string.rep("m", 960))
    for _, spec in ipairs{{empty,true},{looped,false}} do
        local s, tx, rx = session("audio")
        local got = 0
        local file=source.audio{file=spec[1],loop=true}
        assert(tx:set_source(file))
        assert(rx:set_sink(sink.audio{callback=function(data) assert(#data==960); got=got+1 end}))
        assert(s:_start())
        untilReady(function() return spec[2] and file:state()=="eof" or got>=4 end, "loop and empty file")
        close(s)
    end
end

do
    local s, tx, rx = session("audio")
    local invalid=source.audio{callback=function() return "one" end}
    tx:set_source(invalid)
    rx:set_sink(sink.audio{callback=function() error("unexpected delivery") end})
    assert(s:_start())
    untilReady(function() return invalid:state()=="failed" end, "invalid callback bytes")
    assert(invalid:stats().error.source=="media")
    close(s)
    local ok=pcall(source.audio,{format={sample_rate=44100},file="/dev/null"})
    assert(not ok)
    assert(not pcall(source.video,{format={width=33,height=32},file="/dev/null"}))
    assert(not pcall(source.audio,{file="/dev/null",fifo="/dev/null"}))
end

do
    local file, alias = tmp(), tmp()
    write(file, string.rep("s",960))
    assert(os.execute("ln -s " .. file .. " " .. alias))
    for _, spec in ipairs{{alias,false,"failed"},{alias,true,"eof"},{"/dev/null",false,"failed"}} do
        local s, tx, rx = session("audio")
        local a = source.audio{file=spec[1],follow_symlinks=spec[2]}
        tx:set_source(a); s:_start()
        untilReady(function() return a:state()==spec[3] end, "file type and symlink protection")
        close(s)
    end
end

do
    local s, tx, rx = session("audio")
    local invalid=source.audio{callback=function() error("expected-media-error",0) end}
    tx:set_source(invalid); s:_start()
    local seen=false
    for _=1,30 do
        local ok, err=pcall(c.receive,c,0.01)
        if not ok then
            assert(tostring(err):find("expected-media-error",1,true))
            seen=true
            break
        end
    end
    assert(seen and invalid:state()=="failed")
    close(s)
end

do
    local s=assert(ctx:_engine_session())
    local producer=source.audio{callback=function() return string.rep("a",960) end}
    local tx=s:tracks()[1]
    assert(tx and tx:info().direction=="tx" and tx:set_source(producer))
    local info=tx:info()
    assert(info.sample_rate==48000 and info.channels==1 and tx:source(), "track info and attachment getter")
    assert(tx.format==nil, "track info has one canonical accessor")
    assert(s:_start())
    untilReady(function() return producer:stats().queued>=2 end, "engine-facing prefill")
    assert(producer:stats().consumed==0, "engine time must control consumption")
    close(s)
end

do
    local s, tx = session("audio")
    local f, release=ctx:_gate()
    local entered=false
    local pending=source.audio{callback=function()
        entered=true
        f:wait(2)
        return string.rep("r",960)
    end}
    assert(tx:set_source(pending) and s:_start())
    untilReady(function() return entered end, "callback pending before close")
    s:close()
    assert(s:state()=="closed" and not s:drained())
    assert(release("discard"))
    untilReady(function() return s:drained() end, "closed session drains after waiter settles")
    assert(pending:stats().accepted==0 and pending:stats().native_bytes==0)
end

if _VERSION ~= "Lua 5.1" then
    local s, tx, rx = session("audio")
    local called, received=false, false
    local producer=source.audio{callback=function()
        if called then return nil,"eof" end
        called=true
        local state=c:await{_="getAuthorizationState"}
        assert(type(state)=="table", "TDLib await from a managed media producer")
        return string.rep("b",960)
    end}
    local consumer=sink.audio{callback=function(data)
        assert(data==string.rep("b",960)); received=true
    end}
    assert(tx:set_source(producer) and rx:set_sink(consumer) and s:_start())
    untilReady(function() return received and producer:state()=="eof" end,
               "implicit await in media callback")
    close(s)
end

for _, name in ipairs(paths) do os.remove(name) end
print("PASS optional media, pinned ADM/video, PCM, I420, managed callbacks, replay and lifecycle")
