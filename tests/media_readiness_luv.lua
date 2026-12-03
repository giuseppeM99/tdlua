-- SPDX-License-Identifier: BSD-3-Clause
package.cpath = assert(arg[1]) .. "/?.so;" .. package.cpath
package.path = assert(arg[2]) .. "/?.lua;" .. arg[2] .. "/?/init.lua;" .. package.path
local uv = require("luv")
local t = require("tdlua")
local Driver = require("tdlua_eventloop.driver")
local Luv = require("tdlua_eventloop.luv")
t.setLogLevel(0)
local c = t()
local driver = Driver.new({budget=32,slice=8,stall_after=64,on_update=function() end})
driver:add(c)
local host = Luv.new(driver,{uv=uv})
local ctx = assert(c:media())
local name = os.tmpname()
local file = assert(io.open(name,"wb"))
local pcm = string.rep("\010\020",480)
file:write(pcm); file:close()
local function run(ms)
    local timer=uv.new_timer()
    timer:start(ms,0,function() timer:close(); uv.stop() end)
    uv.run()
end
local s = ctx:_local_session()
local tx, rx = s:_add_pair("audio")
local sent = t.media.source.audio{file=name,loop=true}
local callbacks, last = 0, 0
local consumed = t.media.sink.audio{buffering={capacity=4},callback=function(data,info)
    assert(data==pcm and info.sequence>last)
    callbacks=callbacks+1
    last=info.sequence
end}
assert(tx:set_source(sent) and rx:set_sink(consumed) and s:_start())
for _=1,20 do
    if callbacks>0 then break end
    run(50)
end
assert(callbacks>0, "the native source woke the parked host")
local before = sent:stats().consumed
local before_rx = callbacks
uv.sleep(2100)
local stalled = consumed:stats()
assert(sent:stats().consumed > before+75, "native progress while Lua owner is paused")
assert(callbacks==before_rx and stalled.drops>0 and stalled.queued<=4)
local future = c:getMe()
for _=1,20 do
    if callbacks>before_rx and future:ready() then break end
    run(50)
end
assert(callbacks>before_rx and future:ready(), "both media and TDLib progress on the existing host")
local answer = future:wait()
assert(type(answer)=="table")
s:close()
run(120)
assert(s:drained() and not driver:has_work(), "drain and rearm after media stop")
assert(host.poll_active and not host.timer_active, "parked descriptor without periodic work")
local target = os.tmpname()
local native = assert(ctx:_local_session())
local nt, nr = native:_add_pair("audio")
local local_source = t.media.source.audio{file=name,loop=true}
assert(nt:set_source(local_source) and nr:set_sink(t.media.sink.audio{file=target}))
assert(native:_start())
run(100)
local advanced = local_source:stats().consumed
run(120)
assert(local_source:stats().consumed > advanced)
assert(not driver:has_work() and host.poll_active and not host.timer_active,
    "native-only I/O may not keep the host runnable")
native:close()
run(120)
assert(native:drained())
host:stop(); driver:stop()
os.remove(name)
os.remove(target)
print("PASS luv FD wake/rearm, paused owner, bounded RX, and public Future")
