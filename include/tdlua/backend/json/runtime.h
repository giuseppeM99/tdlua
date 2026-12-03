#pragma once
#include "tdlua/common/failure_cleanup.h"
#include "tdlua/common/readiness.h"
#include "tdlua/common/receiver.h"
#include <nlohmann/json.hpp>

struct lua_State;

class JsonRuntime {
  public:
    using Engine = tdlua::receiver::Runtime<nlohmann::json>;
    using Box = Engine::Box;
    static JsonRuntime &instance();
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
    std::int32_t createClient(std::uint64_t owner);
    void send(std::int32_t client, const nlohmann::json &request,
              tdlua::ResponseClass response_class = tdlua::ResponseClass::GenericRaw);
    nlohmann::json execute(const nlohmann::json &request);
    nlohmann::json receive(
        std::int32_t client, double timeout,
        std::shared_ptr<tdlua::receiver::GenericTicket> *ticket = nullptr);
    bool scheduleDisposal(std::int32_t client);
    bool retireReserved(std::int32_t client);
    void rejectShutdown(std::int32_t client);
    bool shutdownPending(std::int32_t client) const { return lifecycle_->shutdownPending(client); }
    void forget(std::int32_t client, bool timed_out = false);
    bool setConsumerInterest(std::int32_t client, bool active)
    { return engine_.setConsumerInterest(client, active); }
    bool setConsumerInterest(std::int32_t client, bool active, bool generic)
    { return engine_.setConsumerInterest(client, active, generic); }
    bool setHandlerRegistered(std::int32_t client, const std::string &type, bool active)
    { return engine_.setHandlerRegistered(client, type, active); }
    bool releaseHandlerRegistration(std::int32_t client,
                                    const std::string &type) noexcept
    { return engine_.releaseHandlerRegistration(client, type); }
#ifdef TDLUA_TESTING
    bool waitForNoOwners()
    {
        return engine_.waitForNoOwners(std::chrono::seconds(3));
    }
    void replaceWithFake(std::int32_t client);
    void injectReceivedForTesting(std::int32_t client, nlohmann::json value);
    bool waitForClassifiedForTesting(
        std::uint64_t count, std::chrono::milliseconds timeout)
    { return engine_.waitForClassified(count, timeout); }
    std::size_t testClientRegistrySize()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return clients_.size();
    }
#endif
    tdlua::receiver::FailureCleanup::Stats cleanupStats() const
    {
        return lifecycle_->stats();
    }
    tdlua::receiver::RuntimeStats stats() const
    {
        return engine_.stats();
    }
    Engine &engine() { return engine_; }
    const std::shared_ptr<tdlua::receiver::ReadinessHub<nlohmann::json>> &hub() const
    {
        return hub_;
    }

  private:
    JsonRuntime();
    std::shared_ptr<tdlua::receiver::FailureCleanup> lifecycle_;
    std::shared_ptr<tdlua::receiver::Source<nlohmann::json>> source_;
    Engine engine_;
    std::shared_ptr<tdlua::receiver::ReadinessHub<nlohmann::json>> hub_;
    std::mutex mutex_;
    std::map<int, std::shared_ptr<Box>> clients_;
};

// VM owner registration is created before any other TDLua finalizable object.
void tdlua_json_initialize_vm(lua_State *L);
void tdlua_json_retain_vm(lua_State *L, int client);
std::uint64_t tdlua_json_vm_owner(lua_State *L);
// 1: live token owned by the calling thread, 0: live token from another
// thread, -1: no live VM token (module not loaded or VM already closed).
int tdlua_json_vm_thread_state(lua_State *L);

#ifdef TDLUA_TESTING
void tdlua_json_test_creation_stage(int stage);
#endif
