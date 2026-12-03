-- SPDX-License-Identifier: BSD-3-Clause
local M = {}

local function local_id(value)
    return type(value) == "number" and value >= 0 and value <= 2147483647 and value % 1 == 0
end

function M.observe(chat_id, trace)
    local observer = {}
    function observer.update(update)
        if update._ ~= "updateChatVideoChat" or update.chat_id ~= chat_id then return end
        local id = update.video_chat and update.video_chat.group_call_id
        if not local_id(id) then return end
        observer.latest = id
        trace("update", id == 0 and "zero" or "positive")
    end
    return observer
end

local function eligible(result, id)
    return result and result._ == "groupCall" and result.id == id and
        result.is_active == true and result.is_video_chat == true and
        result.is_live_story == false and result.is_rtmp_stream == false and
        result.is_joined == false and result.need_rejoin == false
end

local function candidate(snapshot, newest)
    if newest == nil then return snapshot end
    if newest == 0 or snapshot > 0 and snapshot ~= newest then return 0 end
    return newest
end

function M.discover(io, chat_id, observer)
    local deadline = io.now() + 30000000
    local loaded, refreshed = false, false
    local function read(query)
        local limit = math.min(deadline, io.now() + 4000000)
        if limit <= io.now() then return nil end
        local reply = io.request(query, limit)
        io.trace(query._, reply and (reply._ == "error" and "error" or "reply") or "timeout")
        return reply
    end
    while io.now() < deadline do
        local chat = read{_="getChat",chat_id=chat_id}
        if not chat then break end
        local snapshot = chat.video_chat and chat.video_chat.group_call_id
        local recognized = chat._ == "chat" and chat.id == chat_id and local_id(snapshot)
        io.trace("snapshot", recognized and (snapshot == 0 and "zero" or "positive") or "unavailable")
        if recognized then
            local current = candidate(snapshot, observer.latest)
            if current > 0 then
                local group = read{_="getGroupCall",group_call_id=current}
                if not group then break end
                local still_current = candidate(snapshot, observer.latest) == current
                local ok = still_current and eligible(group, current)
                io.trace("group", ok and "eligible" or "ineligible")
                if ok then return current end
                -- An explicit incompatible state must not lead to another join path.
                if still_current and group._ == "groupCall" then return nil end
            end
        end
        if not loaded then
            loaded = true
            if not read{_="loadChats",limit=100} then break end
        elseif recognized and not refreshed and chat.type and chat.type._ == "chatTypeSupergroup" then
            refreshed = true
            if not read{_="getSupergroupFullInfo",supergroup_id=chat.type.supergroup_id} then break end
        end
        io.pump_until(math.min(deadline, io.now() + 500000))
    end
    io.trace("discovery", "blocked")
    return nil
end

return M
