-- SPDX-License-Identifier: BSD-3-Clause
package.cpath = assert(arg[1]) .. "/?.so;" .. package.cpath
local uv = require("luv")
local function now() return uv.hrtime()/1000 end
local function status(key)
    local f=assert(io.open("/proc/self/status"))
    for line in f:lines() do
        local value=line:match("^"..key..":%s*(%d+)")
        if value then f:close(); return tonumber(value) end
    end
    f:close()
end
local res, threads = status("VmRSS"), status("Threads")
local before=now()
local t = require("tdlua")
print(string.format("require_us=%.0f rss_before_kib=%d rss_after_kib=%d threads_before=%d threads_after=%d",
    now()-before,res,status("VmRSS"),threads,status("Threads")))
if not t.capabilities.media.available or arg[2]=="idle" then return end
t.setLogLevel(0)
local c=t()
local ctx=assert(c:media())
local function percentile(a, q)
    return a[math.max(1, math.ceil(#a*q))] or 0
end
local function measure(kind, fmt, n, config)
    collectgarbage("collect")
    local gc0 = collectgarbage("count")
    local s=assert(ctx:_local_session())
    local data=string.rep("A",fmt and fmt.width*fmt.height*3/2 or 960)
    local stats, ages, spacing, count = {}, {}, {}, 0
    local peaks, rss0 = {}, status("VmRSS")
    for i=1,n do
        local tx,rx=s:_add_pair(kind,fmt)
        local generator=t.media.source[kind]{format=fmt,buffering=config,callback=function()
            return data
        end}
        local prev
        local consumer=t.media.sink[kind]{format=fmt,callback=function(payload, info)
            assert(#payload==#data and payload:byte(1)==65 and payload:byte(-1)==65)
            local timestamp=now()
            ages[#ages+1]=math.max(0,timestamp-info.enqueue_us)
            if prev then spacing[#spacing+1]=timestamp-prev end
            prev=timestamp
            count=count+1
        end}
        assert(tx:set_source(generator) and rx:set_sink(consumer))
        stats[i]={generator,consumer}
    end
    local start, cpu=now(), os.clock()
    assert(s:_start())
    local inspect=0
    while now()-start < 2200000 do
        c:receive(0.006)
        if now()>inspect then
            inspect=now()+50000
            for i, pair in ipairs(stats) do
                local tx,rx=pair[1]:stats(),pair[2]:stats()
                local p=peaks[i] or {bytes=0,service=0,target=0}
                p.bytes=math.max(p.bytes,tx.native_bytes+rx.native_bytes)
                p.service=math.max(p.service,tx.service_us)
                p.target=math.max(p.target,tx.target)
                peaks[i]=p
            end
        end
    end
    local duration, rss1, gc1, used=now()-start,status("VmRSS"),collectgarbage("count"),os.clock()-cpu
    local dropped, underrun, max_bytes, max_service, max_target=0,0,0,0,0
    for i,pair in ipairs(stats) do
        local tx,rx=pair[1]:stats(),pair[2]:stats()
        dropped=dropped+tx.drops+rx.drops
        underrun=underrun+tx.underruns
        max_bytes=max_bytes+peaks[i].bytes
        max_service=math.max(max_service,peaks[i].service)
        max_target=math.max(max_target,peaks[i].target)
    end
    table.sort(ages); table.sort(spacing)
    local teardown=now()
    s:close()
    while not s:drained() and now()-teardown < 2000000 do c:receive(0.005) end
    assert(s:drained())
    local drain=now()-teardown
    collectgarbage("collect")
    print(string.format("%s size=%s tracks=%d mode=%s target_ms=%d peak_target_units=%d received=%d elapsed_ms=%.2f rx_p50_us=%.1f rx_p95_us=%.1f rx_p99_us=%.1f cadence_p50_us=%.1f cadence_p99_us=%.1f observed_refill_peak_us=%d sampled_charged_bytes=%d rss_start_kib=%d rss_end_kib=%d lua_heap_start_kib=%.1f lua_heap_end_kib=%.1f lua_heap_after_gc_kib=%.1f cpu_s=%.4f drops=%d underruns=%d drain_us=%.0f",
        kind,fmt and (fmt.width.."x"..fmt.height) or "48000",n,config and config.mode or "auto",
        config and config.duration_ms or 0,max_target,count,duration/1000,percentile(ages,.50),
        percentile(ages,.95),percentile(ages,.99),percentile(spacing,.50),percentile(spacing,.99),
        max_service,max_bytes,rss0,rss1,gc0,gc1,collectgarbage("count"),used,dropped,underrun,drain))
    assert(count>20)
end
for _,ms in ipairs{0,100,150,200} do
    measure("audio",nil,1,ms>0 and {mode="fixed",duration_ms=ms,capacity=22} or nil)
end
for _,fmt in ipairs{{width=1280,height=720,fps=30},{width=1920,height=1080,fps=30}} do
    for n=1,2 do measure("video",fmt,n) end
end
