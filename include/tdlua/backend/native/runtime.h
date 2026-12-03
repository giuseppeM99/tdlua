// Copyright (c) 2018-2026 Giuseppe Marino
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include "tdlua/backend/native/codec.h"
#include "tdlua/common/failure_cleanup.h"
#include "tdlua/common/readiness.h"
#include "tdlua/common/receiver.h"

#include <td/telegram/Client.h>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <set>

struct lua_State;

struct NativeResponse {
    td::ClientManager::ClientId client_id;
    td::ClientManager::RequestId request_id;
    td::td_api::object_ptr<td::td_api::Object> object;
    bool dispatched;
    bool delivery_pending;
    std::shared_ptr<tdlua::receiver::GenericTicket> generic_ticket;

    NativeResponse();
    NativeResponse(NativeResponse &&other) noexcept;
    NativeResponse &operator=(NativeResponse &&other) noexcept;
    NativeResponse(const NativeResponse &) = delete;
    NativeResponse &operator=(const NativeResponse &) = delete;
};

class NativeRuntime final {
public:
    static NativeRuntime &instance();

    using Engine = tdlua::receiver::Runtime<NativeResponse>;
    using Box = Engine::Box;
    std::uint64_t attachVm();
#ifdef TDLUA_MEDIA_ENABLED
    std::shared_ptr<tdlua::internal::Waiter> sendRtc(
        int client, const std::shared_ptr<tdlua::internal::Route> &route,
        const tdlua::internal::Route::Resource &resource, const tdlua::media::RtcRequest &request,
        std::size_t limit, tdlua::internal::Route::Continuation continuation);
#endif
    std::shared_ptr<tdlua::internal::Waiter> sendInternal(
        int client, const std::shared_ptr<tdlua::internal::Route> &route,
        const tdlua::internal::Route::Resource &resource, tdlua::internal::Lane lane,
        const tdlua::internal::GetOption &request, std::size_t reply_limit,
        tdlua::internal::Route::Continuation continuation = {});
    void detachVm(std::uint64_t owner);
    td::ClientManager::ClientId create_client(std::uint64_t owner);
    void send(td::ClientManager::ClientId client_id,
              td::ClientManager::RequestId request_id,
              td::td_api::object_ptr<td::td_api::Function> request,
              tdlua::ResponseClass response_class = tdlua::ResponseClass::GenericRaw);
    NativeResponse receive(td::ClientManager::ClientId client_id, double timeout);
    td::td_api::object_ptr<td::td_api::Object> execute(
        td::td_api::object_ptr<td::td_api::Function> request);
    bool scheduleDisposal(td::ClientManager::ClientId client, std::uint64_t request_id);
    bool retireReserved(td::ClientManager::ClientId client);
    void rejectShutdown(td::ClientManager::ClientId client);
    bool shutdownPending(td::ClientManager::ClientId client) const
    { return lifecycle_->shutdownPending(client); }
    void forget(td::ClientManager::ClientId client_id, bool timed_out = false);
    bool setConsumerInterest(td::ClientManager::ClientId client_id, bool active)
    { return engine_.setConsumerInterest(client_id, active); }
    bool setConsumerInterest(td::ClientManager::ClientId client_id, bool active,
                            bool generic)
    { return engine_.setConsumerInterest(client_id, active, generic); }
    bool setHandlerRegistered(td::ClientManager::ClientId client_id,
                              const std::string &type, bool active)
    {
        // Resolve the name once: the receiver classifies by numeric type and
        // never formats an update.
        return engine_.setHandlerRegistered(client_id, type,
                                            tdlua_native::type_id(type), active);
    }
    bool releaseHandlerRegistration(td::ClientManager::ClientId client_id,
                                    const std::string &type) noexcept
    {
        return engine_.releaseHandlerRegistration(client_id, type);
    }
    Engine &engine() { return engine_; }
    const std::shared_ptr<tdlua::receiver::ReadinessHub<NativeResponse>> &hub() const
    {
        return hub_;
    }
    tdlua::receiver::RuntimeStats stats() const
    {
        return engine_.stats();
    }
    tdlua::receiver::FailureCleanup::Stats cleanupStats() const
    {
        return lifecycle_->stats();
    }
#ifdef TDLUA_TESTING
    std::size_t handlerRegistrationCountForTesting(
        td::ClientManager::ClientId client_id, const std::string &type) const
    { return engine_.handlerRegistrationCountForTesting(client_id, type); }
    bool waitForNoOwners()
    {
        return engine_.waitForNoOwners(std::chrono::seconds(3));
    }
    void replaceWithFake(td::ClientManager::ClientId client_id);
    int concurrentOfflineSend();
    void injectReceivedForTesting(td::ClientManager::ClientId client_id,
                                  td::td_api::object_ptr<td::td_api::Object> object);
#endif

  private:
    NativeRuntime();

    std::shared_ptr<td::ClientManager> manager_;
    std::shared_ptr<tdlua::receiver::FailureCleanup> lifecycle_;
    std::shared_ptr<tdlua::receiver::Source<NativeResponse>> source_;
    Engine engine_;
    std::shared_ptr<tdlua::receiver::ReadinessHub<NativeResponse>> hub_;
    std::mutex mutex_;
    std::map<int, std::shared_ptr<Box>> clients_;
};

void tdlua_native_initialize_vm(lua_State *L);
void tdlua_native_retain_vm(lua_State *L, int client);
std::uint64_t tdlua_native_vm_owner(lua_State *L);
// 1: live token owned by the calling thread, 0: live token from another
// thread, -1: no live VM token (module not loaded or VM already closed).
int tdlua_native_vm_thread_state(lua_State *L);
