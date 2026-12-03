-- SPDX-License-Identifier: BSD-3-Clause
package.cpath=arg[1].."/?.so;"..package.cpath
local uv=require("luv")
local t=require("tdlua")
t.setLogLevel(0)
local c=t()
local session
local received=0
if arg[2]=="active" then
    local format={width=1920,height=1080,fps=30}
    local data=string.rep("x",1920*1080*3/2)
    session=assert(c:media():_local_session())
    for _=1,2 do
        local tx,rx=session:_add_pair("video",format)
        tx:set_source(t.media.source.video{format=format,callback=function() return data end})
        rx:set_sink(t.media.sink.video{format=format,callback=function(bytes)
            assert(#bytes==#data and bytes:byte(1)==120)
            received=received+1
        end})
    end
    assert(session:_start())
end
local function request()
    local start=uv.hrtime()
    local f=c:getMe()
    local delivered
    f:on_complete(function() delivered=uv.hrtime() end)
    local deadline=start+1000000000
    repeat c:receive(0.005) until delivered or uv.hrtime()>deadline
    assert(delivered and f:ready(), "offline Future delivery deadline")
    local value=f:wait()
    assert(type(value)=="table")
    return (delivered-start)/1000
end
request()
local samples={}
for i=1,60 do
    local interval=uv.hrtime()+20000000
    while uv.hrtime()<interval do c:receive(0.005) end
    samples[i]=request()
end
table.sort(samples)
if session then
    assert(received>30)
    session:close()
    local deadline=uv.hrtime()+1000000000
    repeat c:receive(0.005) until session:drained() or uv.hrtime()>deadline
    assert(session:drained())
end
print(string.format("%s n=%d video_1080p_frames=%d future_p50_us=%.1f future_p95_us=%.1f future_max_us=%.1f",
    arg[2],#samples,received,samples[30],samples[57],samples[60]))
