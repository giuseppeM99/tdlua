-- SPDX-License-Identifier: BSD-3-Clause
package.cpath=assert(arg[1]).."/?.so;"..package.cpath
local uv=require("luv")
local function sample()
    local rss, threads
    for line in io.lines("/proc/self/status") do
        rss=rss or tonumber(line:match("^VmRSS:%s+(%d+)"))
        threads=threads or tonumber(line:match("^Threads:%s+(%d+)"))
    end
    return rss,threads
end
local _,initial=sample()
local start=uv.hrtime()
local t=require("tdlua")
local after=uv.hrtime()
local rss,threads=sample()
print(string.format("require_us=%.1f rss_kib=%d threads_before=%d threads_required=%d",
    (after-start)/1000,rss,initial,threads))
if t.capabilities.media.private and arg[2]=="factory" then
    local before_cpu=os.clock()
    start=uv.hrtime()
    assert(t.media._rtc_smoke())
    after=uv.hrtime()
    local newrss,now=sample()
    print(string.format("factory_smoke_us=%.1f cpu_s=%.4f rss_kib=%d threads_after_stop=%d",
        (after-start)/1000,os.clock()-before_cpu,newrss,now))
end
