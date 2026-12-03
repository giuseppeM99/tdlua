-- SPDX-License-Identifier: BSD-3-Clause
package.cpath=assert(arg[1]).."/?.so;"..package.cpath
local t=require("tdlua")
t.setLogLevel(0)
assert(t.capabilities.media.private and t.capabilities.media.group_rtc and t.capabilities.media.presentation)
assert(t.media._rtc_controlled_smoke())
print("PASS controlled I1 route, private lazy/accept/compensation, group join/churn/DROP/ADD, presentation and E2E lifecycle and rollback")
local smoke, decoded = t.media._rtc_smoke()
assert(smoke)
assert(decoded.format.width == 320 and decoded.format.height == 180)
assert(decoded.format.unit_bytes == decoded.bytes and decoded.rotation == 90)
print("PASS Lua video metadata describes the decoded frame, not the sink defaults")
print("PASS pinned private/group/presentation/conference factory construction, distinct main and presentation offers and native teardown")
local c=t()
local calls=assert(c:media())
local function pump(predicate)
    for _=1,100 do
        if predicate() then return end
        c:receive(0.01)
    end
    error("offline coordinator timeout")
end
local s=c:call(1)
assert(s:kind()=="private" and s:state().transport=="connecting")
local ready=s:ready()
pump(function() return s:state().lifecycle=="failed" and ready:ready() end)
assert(s:state().engine_stopped and not s:state().ready)
assert(s:state().error.source=="media")
assert(s:drained())
local g=calls:join_video_chat(1)
pump(function() return g:state().lifecycle=="failed" end)
assert(g:kind()=="group_rtc" and g:drained())
assert(c:executeSync{_="getOption",name="version"}.value=="1.8.71")
print("PASS Lua aliases, Future, pre-authenticated local TDLib rejection, raw API")

-- Exhaust transport leases before admitting a sequential callback.
local local_session=calls:_local_session()
local tx,rx=local_session:_add_pair("audio")
local produced,delivered=0,0
local source=t.media.source.audio{mode="sequential",callback=function()
    produced=produced+1
    if produced==2 then return nil,"eof" end
    return string.rep("a",960)
end}
assert(tx:set_source(source))
assert(rx:set_sink(t.media.sink.audio{callback=function(data)
    assert(data==string.rep("a",960)); delivered=delivered+1
end}))
local release=calls:_hold_credits(source)
assert(local_session:_start())
for _=1,10 do c:receive(0.01) end
assert(produced==0 and source:state()=="active")
release()
pump(function() return delivered==1 and source:state()=="eof" end)
assert(produced==2)
local_session:close()
pump(function() return local_session:drained() end)
c:receive(0)
print("PASS sequential callback waits for released credit, produces and delivers once")

-- Occupy the entire managed admission budget with suspended handlers.
local gate, finish=calls:_gate()
local blocked={}
local started=0
local function suspended()
    started=started+1
    gate:wait(10)
end
for n=1,3 do
    local s=calls:_local_session()
    blocked[n]=s
    for _=1,8 do
        local first,last=s:_add_pair("audio")
        for _,track in ipairs{first,last} do
            track:onState(suspended); track:onFormat(suspended)
        end
        local input=t.media.source.audio{callback=function()return nil,"eof" end}
        local output=t.media.sink.audio{callback=function()end}
        input:onState(suspended); output:onState(suspended)
        first:set_source(input); last:set_sink(output)
    end
end
local queued=calls:_local_session()
pump(function() return started>=128 end)
local terminal=0
queued:onState(function() error("superseded media handler") end)
queued:onState(function(state) assert(state=="closed"); terminal=terminal+1 end)
queued:close()
for _=1,6 do c:receive(0.01) end
assert(terminal==0)
assert(finish("free"))
pump(function() return terminal==1 end)
queued:off("state"); queued:off("state")
for _,session in ipairs(blocked) do session:close() end
pump(function()
    for _,session in ipairs(blocked) do if not session:drained() then return false end end
    return true
end)
assert(terminal==1)
print("PASS terminal notification retained under saturation and handler replacement")
