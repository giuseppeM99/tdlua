-- SPDX-License-Identifier: BSD-3-Clause
package.cpath=assert(arg[1]).."/?.so;"..package.cpath
local t=require("tdlua")
t.setLogLevel(0)
local file=assert(io.open(assert(arg[2]),"rb"))
local bytes=file:read("*a")
file:close()
assert(t.media._broadcast_smoke(bytes))
print("PASS pinned unified decoder, native PCM/I420 sinks, NotReady and drain")
