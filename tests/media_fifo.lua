-- SPDX-License-Identifier: BSD-3-Clause
package.cpath=arg[1].."/?.so;"..package.cpath
local t=require("tdlua")
t.setLogLevel(0)
local c=t()
local scenario, fifo, file = arg[2], arg[3], arg[4]
local ctx=assert(c:media())
local s=ctx:_local_session()
local tx, rx, e
local function size(path)
    local f=io.open(path,"rb")
    if not f then return 0 end
    local n=f:seek("end"); f:close(); return n
end
if scenario=="input" then
    tx,rx=s:_add_pair("audio")
    e=t.media.source.audio{fifo=fifo}
    tx:set_source(e)
    rx:set_sink(t.media.sink.audio{file=file})
elseif scenario=="output" then
    local format={width=128,height=128,fps=20}
    tx,rx=s:_add_pair("video",format)
    e=t.media.sink.video{fifo=fifo,format=format,buffering={capacity=2}}
    tx:set_source(t.media.source.video{file=file,format=format})
    rx:set_sink(e)
else
    tx,rx=s:_add_pair("audio")
    e=t.media.sink.audio{fifo=fifo}
    rx:set_sink(e)
    tx:set_source(t.media.source.audio{file=file,loop=true})
end
s:_start()
print("ready"); io.stdout:flush()
if scenario=="input" or scenario=="output" then
    for _=1,240 do
        if e:state()=="failed" and (scenario~="input" or size(file)==3840) then break end
        c:receive(0.02)
    end
    assert(e:state()=="failed" and e:stats().error.message=="fifo_disconnected")
    assert(e:stats().partial>0, "partial I/O required")
else
    for _=1,20 do c:receive(0.02) end
    assert(e:state()=="active" and e:stats().consumed==0)
end
s:close()
for _=1,50 do
    if s:drained() then break end
    c:receive(0.02)
end
assert(s:drained())
print("PASS FIFO " .. scenario)
