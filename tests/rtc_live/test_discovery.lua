-- SPDX-License-Identifier: BSD-3-Clause
local folder = assert(arg[0]:match("^(.*[/])"))
local module = dofile(folder .. "discovery.lua")
local function group(id, overrides)
    local answer = {_="groupCall", id=id, is_active=true, is_video_chat=true,
        is_live_story=false, is_rtmp_stream=false, is_joined=false, need_rejoin=false}
    for key, value in pairs(overrides or {}) do answer[key] = value end
    return answer
end
local function run(actions, finish)
    local micros, count, trace, requests = 0, 0, {}, {}
    local obs = module.observe(-1234, function(k,v) trace[#trace+1]=k.."="..v end)
    local function update(id, chat)
        obs.update{_="updateChatVideoChat",chat_id=chat or -1234,video_chat={group_call_id=id}}
    end
    local io = {
        trace = function(k,v) trace[#trace+1]=k.."="..v end,
        now = function() return micros end,
        pump_until = function(deadline) micros=deadline end,
        request = function(q, deadline)
            assert(deadline <= 30000000 and deadline <= micros+4000000)
            count = count+1
            requests[#requests+1] = q
            micros = math.min(deadline, micros+100000)
            if actions.step then return actions.step(q, count, update) end
            return actions[q._]
        end,
    }
    if actions.before then actions.before(update) end
    local id = module.discover(io,-1234,obs)
    finish(id,micros,trace,requests)
end
local function chat(id, key)
    return {_="chat",id=key or -1234,type={_="chatTypeSupergroup",supergroup_id=1234},
            video_chat={group_call_id=id}}
end

run({getChat=chat(79), getGroupCall=group(79)},function(id,_,_,queries)
    assert(id==79 and #queries==2 and queries[2].group_call_id==79)
end)
run({step=function(q,n,update)
    if q._=="getChat" then return chat(0) end
    if q._=="loadChats" then update(42,-9999); return {_="ok"} end
    if q._=="getSupergroupFullInfo" then
        assert(q.supergroup_id==1234)
        update(61)
        return {_="supergroupFullInfo"}
    end
    if q._=="getGroupCall" then assert(q.group_call_id==61); return group(61) end
    error(q._)
end},function(id,_,_,queries) assert(id==61 and #queries==6) end)
run({getChat=chat(0), loadChats={_="ok"}, getSupergroupFullInfo={_="supergroupFullInfo"},
     before=function(update) update(53,-9999); update(99.5) end},
    function(id,us,_,queries)
        assert(id==nil and us==30000000)
        for _,q in ipairs(queries) do assert(q._~="getGroupCall") end
    end)
run({getChat=chat(75), getGroupCall=group(75), loadChats={_="ok"},
     getSupergroupFullInfo={_="supergroupFullInfo"}, before=function(update) update(0) end},
    function(id,us,_,queries)
        assert(not id and us==30000000)
        for _,q in ipairs(queries) do assert(q._~="getGroupCall") end
    end)
run({getChat=chat(75), getGroupCall=group(75), loadChats={_="ok"},
     getSupergroupFullInfo={_="supergroupFullInfo"}, before=function(update) update(76) end},
    function(id,us) assert(not id and us==30000000) end)
run({getChat=chat(71,-9999), loadChats={_="ok"}, before=function(update) update(71) end},
    function(id,us,_,queries)
        assert(not id and us==30000000)
        for _,q in ipairs(queries) do assert(q._~="getGroupCall") end
    end)
for _,answer in ipairs({group(99),group(42,{is_joined=true}),group(42,{is_rtmp_stream=true}),
                        group(42,{is_video_chat=false}),group(42,{need_rejoin=true}),
                        group(42,{is_active=false}),group(42,{is_live_story=true})}) do
    run({getChat=chat(42),getGroupCall=answer},function(id,_,_,queries)
        assert(not id and #queries==2)
    end)
end
run({getChat=chat(20)},function(id,_,trace) assert(not id and trace[#trace]=="discovery=blocked") end)
run({step=function(q,n,update)
    if n==1 then return chat(80) end
    if q._=="getGroupCall" then update(0); return group(80) end
end},function(id) assert(not id) end)
print("PASS discovery: local IDs, authorized updates, zero and conflict, stale reply, incompatible mode, timeout")
