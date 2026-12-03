// Copyright (c) 2018-2026 Giuseppe Marino
// SPDX-License-Identifier: BSD-3-Clause

#include "tdlua/backend/native/runtime.h"

#include <chrono>
#include <iostream>
#include <string>
#include <utility>

NativeResponse::NativeResponse()
    : client_id(0), request_id(0), object(nullptr), dispatched(false), delivery_pending(false),
      generic_ticket()
{
}

NativeResponse::NativeResponse(NativeResponse &&other) noexcept
    : client_id(other.client_id), request_id(other.request_id),
      object(std::move(other.object)), dispatched(other.dispatched),
      delivery_pending(other.delivery_pending), generic_ticket(std::move(other.generic_ticket))
{
}

NativeResponse &NativeResponse::operator=(NativeResponse &&other) noexcept
{
    if (this != &other) {
        client_id = other.client_id;
        request_id = other.request_id;
        object = std::move(other.object);
        dispatched = other.dispatched;
        delivery_pending = other.delivery_pending;
        generic_ticket = std::move(other.generic_ticket);
    }
    return *this;
}

#ifdef TDLUA_MEDIA_ENABLED
#include "rtc.h"
#endif

namespace {
namespace in = tdlua::internal;
namespace api = td::td_api;

void copyText(const std::string &text, std::size_t limit, in::Reply &reply)
{
    if (text.size() <= limit) reply.text = text;
    else reply.kind = in::ReplyKind::Oversize;
}
using Ledger = tdlua::receiver::FailureCleanup;
using Envelope = tdlua::receiver::Envelope<NativeResponse>;
#ifdef TDLUA_TESTING
std::mutex test_mutex;
std::condition_variable test_changed;
bool test_paused = false, test_entered = false, cleanup_paused = false, cleanup_entered = false;
std::uint64_t test_terminal_acks = 0, test_waited_terminal_acks = 0;
std::atomic<bool> test_hold_terminal{false};
std::atomic<int> test_fault_before{0}, test_fault_after{0}, test_fault_create{0};
std::atomic<int> test_fault_send{0};
void testNotify()
{
    std::lock_guard<std::mutex> lock(test_mutex);
    test_changed.notify_all();
}
NativeRuntime::Engine::Hooks testHooks()
{
    NativeRuntime::Engine::Hooks hooks;
    hooks.before_publish = [](const Envelope &) {
        if (test_fault_before.exchange(0))
            throw std::bad_alloc();
    };
    hooks.after_publish = [] {
        if (test_fault_after.exchange(0))
            throw std::bad_alloc();
        testNotify();
    };
    return hooks;
}
#endif
bool isTerminalObject(const td::td_api::Object &object)
{
    return object.get_id() == td::td_api::updateAuthorizationState::ID &&
           static_cast<const td::td_api::updateAuthorizationState &>(object)
                   .authorization_state_->get_id() ==
               td::td_api::authorizationStateClosed::ID;
}
bool isTerminal(const td::ClientManager::Response &response)
{
    return response.request_id == 0 && response.object &&
           response.object->get_id() == td::td_api::updateAuthorizationState::ID &&
           static_cast<const td::td_api::updateAuthorizationState &>(*response.object)
                   .authorization_state_->get_id() == td::td_api::authorizationStateClosed::ID;
}
class NativeSource final : public tdlua::receiver::Source<NativeResponse>,
                           private Ledger::Transport {
  public:
    NativeSource(std::shared_ptr<td::ClientManager> manager, std::shared_ptr<Ledger> ledger)
        : manager_(std::move(manager)), ledger_(std::move(ledger))
    {
    }
    bool projectUpdate(const Envelope &item, const in::Route &route,
                       in::Update &update) const override
    {
        if (!item.value.object) return false;
        const auto &object = *item.value.object;
        switch (object.get_id()) {
        case api::updateAuthorizationState::ID:
            return route.wants(in::UpdateKind::Authorization);
        case api::updateOption::ID: {
            update.kind = in::UpdateKind::Option;
            const auto &name = static_cast<const api::updateOption &>(object).name_;
            if (!route.wants(update.kind) || name.size() > 256) return false;
            update.name = name;
            return true;
        }
        case api::updateCall::ID: {
            update.kind = in::UpdateKind::Call;
            const auto &call = static_cast<const api::updateCall &>(object).call_;
            if (!route.wants(update.kind) || !call || call->id_ <= 0) return false;
            update.local_id = call->id_;
#ifdef TDLUA_MEDIA_ENABLED
            auto projected = std::make_shared<tdlua::media::RtcUpdate>();
            projected->call = tdlua::media::native_rtc::call(*call);
            update.rtc = std::move(projected);
#endif
            return true;
        }
        case api::updateGroupCall::ID: {
            update.kind = in::UpdateKind::GroupCall;
            const auto &call = static_cast<const api::updateGroupCall &>(object).group_call_;
            if (!route.wants(update.kind) || !call || call->id_ <= 0) return false;
            update.local_id = call->id_;
#ifdef TDLUA_MEDIA_ENABLED
            auto projected = std::make_shared<tdlua::media::RtcUpdate>();
            projected->group = tdlua::media::native_rtc::group(*call);
            update.rtc = std::move(projected);
#endif
            return true;
        }
#ifdef TDLUA_MEDIA_ENABLED
        case api::updateGroupCallParticipants::ID: {
            update.kind = in::UpdateKind::GroupMembership;
            const auto &record = static_cast<const api::updateGroupCallParticipants &>(object);
            if (!route.wants(update.kind) || record.group_call_id_ <= 0) return false;
            update.local_id = record.group_call_id_;
            auto projected = std::make_shared<tdlua::media::RtcUpdate>();
            if (record.participant_user_ids_.size() <= tdlua::media::max_members)
                projected->members = record.participant_user_ids_;
            update.rtc = std::move(projected);
            return true;
        }
        case api::updateNewCallSignalingData::ID: {
            update.kind = in::UpdateKind::CallSignal;
            const auto &record = static_cast<const api::updateNewCallSignalingData &>(object);
            if (!route.wants(update.kind) || record.call_id_ <= 0) return false;
            update.local_id = record.call_id_;
            auto projected = std::make_shared<tdlua::media::RtcUpdate>();
            projected->signal = tdlua::media::native_rtc::bounded(record.data_, tdlua::media::max_signal);
            update.rtc = std::move(projected);
            return true;
        }
        case api::updateGroupCallParticipant::ID: {
            update.kind = in::UpdateKind::GroupParticipant;
            const auto &record = static_cast<const api::updateGroupCallParticipant &>(object);
            if (!route.wants(update.kind) || record.group_call_id_ <= 0 || !record.participant_) return false;
            update.local_id = record.group_call_id_;
            auto projected = std::make_shared<tdlua::media::RtcUpdate>();
            projected->participant = tdlua::media::native_rtc::participant(*record.participant_);
            update.rtc = std::move(projected);
            return true;
        }
#endif
        default:
            return false;
        }
    }

    in::Reply projectReply(const Envelope &item, std::size_t limit) const override
    {
        in::Reply reply;
        if (!item.value.object) return reply;
        const auto &object = *item.value.object;
        switch (object.get_id()) {
        case api::error::ID: {
            const auto &error = static_cast<const api::error &>(object);
            reply.kind = in::ReplyKind::Error;
            reply.number = error.code_;
            copyText(error.message_, limit, reply);
            break;
        }
        case api::optionValueString::ID:
            reply.kind = in::ReplyKind::Text;
            copyText(static_cast<const api::optionValueString &>(object).value_, limit, reply);
            break;
        case api::optionValueInteger::ID:
            reply.kind = in::ReplyKind::Integer;
            reply.number = static_cast<const api::optionValueInteger &>(object).value_;
            break;
        case api::optionValueBoolean::ID:
            reply.kind = in::ReplyKind::Boolean;
            reply.number = static_cast<const api::optionValueBoolean &>(object).value_;
            break;
        case api::optionValueEmpty::ID:
            reply.kind = in::ReplyKind::Empty;
            break;
#ifdef TDLUA_MEDIA_ENABLED
        case api::groupCallStreams::ID: {
            reply.kind = in::ReplyKind::StreamEdge;
            const auto &streams = static_cast<const api::groupCallStreams &>(object).streams_;
            if (streams.size() <= 32)
                for (const auto &stream : streams) {
                    if (!stream || stream->channel_id_ != 1) continue;
                    const auto edge = stream->time_offset_;
                    if (edge > 2000 && edge < 9007199254740992LL)
                        reply.number = reply.number ? std::min(reply.number, edge) : edge;
                }
            break;
        }
        case api::data::ID:
            reply.kind = in::ReplyKind::Bytes;
            copyText(static_cast<const api::data &>(object).data_, limit, reply);
            break;
        case api::user::ID:
            reply.kind = in::ReplyKind::Integer;
            reply.number = static_cast<const api::user &>(object).id_;
            break;
        case api::groupCallInfo::ID: {
            const auto &result = static_cast<const api::groupCallInfo &>(object);
            reply.kind = in::ReplyKind::GroupInfo;
            reply.number = result.group_call_id_;
            reply.text = tdlua::media::native_rtc::bounded(result.join_payload_, limit);
            break;
        }
        case api::ok::ID:
            reply.kind = in::ReplyKind::Ok;
            break;
        case api::callId::ID:
            reply.kind = in::ReplyKind::CallId;
            reply.number = static_cast<const api::callId &>(object).id_;
            break;
        case api::text::ID:
            reply.kind = in::ReplyKind::Text;
            copyText(static_cast<const api::text &>(object).text_, limit, reply);
            break;
        case api::groupCall::ID: {
            auto projected = std::make_shared<tdlua::media::RtcUpdate>();
            projected->group = tdlua::media::native_rtc::group(static_cast<const api::groupCall &>(object));
            reply.kind = in::ReplyKind::Group;
            reply.rtc = std::move(projected);
            break;
        }
#endif
        }
        return reply;
    }
    NativeRuntime::Engine *engine = nullptr;
    void terminalPublished(int id) override
    {
        ledger_->acknowledgeTerminal(id);
#ifdef TDLUA_TESTING
        {
            std::lock_guard<std::mutex> lock(test_mutex);
            ++test_terminal_acks;
            test_changed.notify_all();
        }
#endif
    }
    bool receive(std::chrono::milliseconds timeout, Envelope &item) override
    {
#ifdef TDLUA_TESTING
        {
            std::unique_lock<std::mutex> lock(test_mutex);
            if (test_paused) {
                test_entered = true;
                test_changed.notify_all();
                test_changed.wait(lock, [] { return !test_paused; });
                test_entered = false;
            }
            if (!injected_.empty()) {
                item = std::move(injected_.front());
                injected_.pop_front();
                lock.unlock();
                if (engine && engine->capturesInternalTiming())
                    item.backend_received = in::Waiter::Clock::now();
                if (!in::isInternalId(item.request_id) ||
                    (engine && engine->expectsInternalReply(item.client, item.request_id)))
                    ledger_->observe(item.client, item.terminal);
                return true;
            }
        }
        testNotify(); // receive_calls was incremented before the source call
        if (!test_hold_terminal.load() && !held_.empty()) {
            item = std::move(held_.front());
            held_.pop_front();
            return true;
        }
#endif
        auto response = manager_->receive(timeout.count() / 1000.0);
        if (!response.object)
            return false;
        if (engine && engine->capturesInternalTiming())
            item.backend_received = in::Waiter::Clock::now();
        item.client = response.client_id;
        item.terminal = isTerminal(response);
        item.request_id = response.request_id;
        if (response.request_id == 0 && engine)
            engine->classifyForRetentionId(response.client_id, item,
                                           response.object->get_id());
        // This public terminal is synthesized after ClientManager retires its
        // actor/callback. Inspect scalars before the sole object_ptr move.
        if (!in::isInternalId(item.request_id) ||
            (engine && engine->expectsInternalReply(item.client, item.request_id)))
            ledger_->observe(item.client, item.terminal);
        item.value.client_id = response.client_id;
        item.value.request_id = response.request_id;
        item.value.object = std::move(response.object);
#ifdef TDLUA_TESTING
        if (item.terminal && test_hold_terminal.load()) {
            held_.push_back(std::move(item));
            return false;
        }
#endif
        return true;
    }
    void cleanupAfterFailure(std::chrono::milliseconds timeout) noexcept override
    {
        try {
#ifdef TDLUA_TESTING
            {
                std::unique_lock<std::mutex> lock(test_mutex);
                cleanup_entered = true;
                test_changed.notify_all();
                test_changed.wait(lock, [] { return !cleanup_paused; });
            }
            held_.clear(); // metadata already recorded; no Lua or hook is called
#endif
            ledger_->drain(*this, std::chrono::seconds(5), timeout);
            if (ledger_->stats().phase != Ledger::Phase::Quiescent)
                std::cerr << "tdlua: native TDLib cleanup incomplete; process teardown is not "
                             "proven safe\n";
        } catch (...) { /* best effort; no exception crosses the worker boundary */
        }
    }

#ifdef TDLUA_TESTING
    void inject(Envelope item)
    {
        std::lock_guard<std::mutex> lock(test_mutex);
        injected_.push_back(std::move(item));
        test_changed.notify_all();
    }
#endif

  private:
    void close(int id) override
    {
        manager_->send(id, 1, td::td_api::make_object<td::td_api::close>());
    }
    Ledger::Event receive(std::chrono::milliseconds timeout) override
    {
        auto response = manager_->receive(timeout.count() / 1000.0);
        Ledger::Event event;
        event.item = bool(response.object);
        if (event.item) {
            event.client = response.client_id;
            event.terminal = isTerminal(response);
        }
        return event; // object_ptr destroyed exactly once on this worker
    }
    void terminal(int id) override
    {
        engine->cleanupTerminal(id);
    }
    std::shared_ptr<td::ClientManager> manager_;
    std::shared_ptr<Ledger> ledger_;
#ifdef TDLUA_TESTING
    std::deque<Envelope> held_;
    std::deque<Envelope> injected_;
#endif
};
} // namespace
NativeRuntime &NativeRuntime::instance()
{
    // The resident runtime/manager outlive VM handles. NODELETE prevents unload;
    // actor retirement still requires terminal consumption, including Failed.
    static NativeRuntime *runtime = new NativeRuntime();
    return *runtime;
}
NativeRuntime::NativeRuntime()
    : manager_(std::make_shared<td::ClientManager>()), lifecycle_(std::make_shared<Ledger>()),
      source_(std::make_shared<NativeSource>(manager_, lifecycle_)),
      engine_(source_, std::chrono::milliseconds(100)
#ifdef TDLUA_TESTING
                           ,
              testHooks()
#endif
      ),
      hub_(std::make_shared<tdlua::receiver::ReadinessHub<NativeResponse>>())
{
    engine_.setReadinessSink(hub_);
    static_cast<NativeSource *>(source_.get())->engine = &engine_;
}
std::uint64_t NativeRuntime::attachVm()
{
    const std::uint64_t owner = engine_.attachOwner();
    try {
        hub_->attachOwner(owner);
    } catch (...) {
        engine_.detachOwner(owner);
        throw;
    }
    return owner;
}
void NativeRuntime::detachVm(std::uint64_t owner)
{
    engine_.detachOwner(owner);
    hub_->detachOwner(owner);
}
td::ClientManager::ClientId NativeRuntime::create_client(std::uint64_t owner)
{
    int reserved = 0;
    try {
        auto registration = engine_.createClient(owner, [&] {
            reserved = manager_->create_client_id();
            lifecycle_->registerClient(reserved);
#ifdef TDLUA_TESTING
            if (test_fault_create.exchange(0))
                throw std::bad_alloc();
#endif
            return reserved;
        });
        // Bind before publishing the facade. The catch below retires the
        // reserved identity, so the receiver never keeps a client without
        // backend state.
        hub_->bindClient(owner, registration.first, registration.second);
        std::lock_guard<std::mutex> lock(mutex_);
        clients_.emplace(registration.first, registration.second);
        return registration.first;
    } catch (...) {
        // No application can send this not-yet-exposed identity. Retirement
        // never sends close, which would instantiate an otherwise unused actor.
        if (reserved) {
            lifecycle_->retireUnused(reserved);
            engine_.cleanupTerminal(reserved);
            engine_.forget(reserved);
        }
        throw;
    }
}
void NativeRuntime::send(td::ClientManager::ClientId id, td::ClientManager::RequestId request_id,
                         td::td_api::object_ptr<td::td_api::Function> request,
                         tdlua::ResponseClass response_class)
{
#ifdef TDLUA_TESTING
    if (test_fault_send.exchange(0)) throw std::bad_alloc();
#endif
    const bool close = request &&
                       (request->get_id() == td::td_api::close::ID ||
                        request->get_id() == td::td_api::destroy::ID);
    if (!engine_.admitSend(*lifecycle_, id, close, request_id, response_class))
        return;
    try {
        manager_->send(id, request_id, std::move(request));
    } catch (...) {
        lifecycle_->endSend(id, close, false);
        engine_.endSend(id, close, request_id, false);
        throw;
    }
    lifecycle_->endSend(id, close, true);
    engine_.endSend(id, close, request_id, true);
}
std::shared_ptr<in::Waiter> NativeRuntime::sendInternal(
    int client, const std::shared_ptr<in::Route> &route, const in::Route::Resource &resource,
    in::Lane lane, const in::GetOption &request, std::size_t reply_limit,
    in::Route::Continuation continuation)
{
    return engine_.sendInternal(*lifecycle_, client, route, resource, lane,
        {request.name.size(), reply_limit}, std::move(continuation),
        [&](std::uint64_t id) {
            auto function = api::make_object<api::getOption>(request.name);
            return [this, client, id, function = std::move(function)]() mutable {
                manager_->send(client, id, std::move(function));
            };
        });
}

#ifdef TDLUA_MEDIA_ENABLED
std::shared_ptr<in::Waiter> NativeRuntime::sendRtc(
    int client, const std::shared_ptr<in::Route> &route, const in::Route::Resource &resource,
    const tdlua::media::RtcRequest &request, std::size_t limit, in::Route::Continuation continuation)
{
    return engine_.sendInternal(*lifecycle_, client, route, resource, request.broadcast() ? in::Lane::Broadcast :
        request.crypto() ? in::Lane::Crypto : in::Lane::Control,
        {request.charge(), limit}, std::move(continuation), [&](std::uint64_t id) {
            auto function = tdlua::media::native_rtc::request(request);
            return [this, client, id, function = std::move(function)]() mutable {
                manager_->send(client, id, std::move(function));
            };
        });
}
#endif

NativeResponse NativeRuntime::receive(td::ClientManager::ClientId id, double timeout)
{
    std::shared_ptr<Box> box;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = clients_.find(id);
        if (found == clients_.end())
            return NativeResponse();
        box = found->second;
    }
    Envelope item;
    const auto status = engine_.receiveMailbox(id, *box, timeout, item);
    if (status == tdlua::receiver::Pop::Failed)
        throw std::runtime_error(tdlua::receiver::failureMessage(box->failure()));
    if (status != tdlua::receiver::Pop::Item) return NativeResponse();
    item.value.generic_ticket = std::move(item.generic_ticket);
    return std::move(item.value);
}
td::td_api::object_ptr<td::td_api::Object>
NativeRuntime::execute(td::td_api::object_ptr<td::td_api::Function> request)
{
    engine_.checkHealthy();
    return td::ClientManager::execute(std::move(request));
}
bool NativeRuntime::scheduleDisposal(td::ClientManager::ClientId client, std::uint64_t request_id)
{
    return engine_.scheduleDisposal(client, [this, client, request_id] {
        send(client, request_id, td::td_api::make_object<td::td_api::close>());
    });
}
bool NativeRuntime::retireReserved(td::ClientManager::ClientId client)
{
    if (!lifecycle_->retireReserved(client))
        return false;
    // No actor or receive item can exist for an identity never materialized.
    engine_.cleanupTerminal(client);
    forget(client);
    return true;
}
void NativeRuntime::rejectShutdown(td::ClientManager::ClientId client)
{
    lifecycle_->rejectShutdown(client);
}
void NativeRuntime::forget(td::ClientManager::ClientId id, bool timed_out)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clients_.erase(id);
    }
    engine_.forget(id, timed_out);
}
#ifdef TDLUA_TESTING
void NativeRuntime::replaceWithFake(td::ClientManager::ClientId id)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clients_.erase(id);
    }
    if (!lifecycle_->materialized(id)) {
        lifecycle_->retireUnused(id);
        engine_.discardUnmaterializedClient(id);
    } else {
        send(id, 1, td::td_api::make_object<td::td_api::close>());
        engine_.forget(id);
    }
}
int NativeRuntime::concurrentOfflineSend()
{
    std::vector<int> clients;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &client : clients_)
            clients.push_back(client.first);
    }
    std::atomic<int> errors{0};
    std::vector<std::thread> producers;
    try {
        for (int id : clients)
            producers.emplace_back([&, id] {
                try {
                    for (unsigned j = 1; j <= 100; ++j) {
                        send(id, 1000000 + j,
                             td::td_api::make_object<td::td_api::getOption>("version"));
                        auto result = execute(
                            td::td_api::make_object<td::td_api::getTextEntities>("offline"));
                        if (!result || result->get_id() != td::td_api::textEntities::ID)
                            ++errors;
                    }
                } catch (...) {
                    ++errors;
                }
            });
    } catch (...) {
        for (auto &producer : producers)
            producer.join();
        throw;
    }
    for (auto &producer : producers)
        producer.join();
    return errors ? 0 : static_cast<int>(clients.size());
}
void NativeRuntime::injectReceivedForTesting(
    td::ClientManager::ClientId client_id,
    td::td_api::object_ptr<td::td_api::Object> object)
{
    Envelope item;
    item.client = client_id;
    item.terminal = object && isTerminalObject(*object);
    if (object)
        item.event_type_id = object->get_id();
    item.value.client_id = client_id;
    item.value.object = std::move(object);
    static_cast<NativeSource *>(source_.get())->inject(std::move(item));
}
extern "C" void tdlua_native_test_inject(int client, int value, int terminal)
{
    td::td_api::object_ptr<td::td_api::Object> object;
    if (terminal) {
        object = td::td_api::make_object<td::td_api::updateAuthorizationState>(
            td::td_api::make_object<td::td_api::authorizationStateClosed>());
    } else {
        object = td::td_api::make_object<td::td_api::updateOption>(
            "tdlua_probe",
            td::td_api::make_object<td::td_api::optionValueString>(
                std::to_string(value)));
    }
    NativeRuntime::instance().injectReceivedForTesting(client, std::move(object));
}
#ifdef TDLUA_MEDIA_ENABLED
extern "C" void tdlua_native_test_inject_rtc_call(int client, int call, int terminal)
{
    api::object_ptr<api::CallState> state;
    if (terminal) state = api::make_object<api::callStateError>(api::make_object<api::error>(400, "synthetic terminal"));
    else state = api::make_object<api::callStatePending>(false, true);
    auto value = api::make_object<api::call>(call, 0, 789, false, false, std::move(state));
    NativeRuntime::instance().injectReceivedForTesting(client,
        api::make_object<api::updateCall>(std::move(value)));
}
#endif

extern "C" void tdlua_native_test_inject_call(int client, int local_id)
{
    auto call = api::make_object<api::call>();
    call->id_ = local_id;
    call->state_ = api::make_object<api::callStateHangingUp>();
    NativeRuntime::instance().injectReceivedForTesting(
        client, api::make_object<api::updateCall>(std::move(call)));
}
extern "C" int tdlua_native_test_parallel()
{
    return NativeRuntime::instance().concurrentOfflineSend();
}
extern "C" bool
tdlua_native_test_wait(const std::function<bool(const tdlua::receiver::RuntimeStats &)> &predicate,
                       int timeout_ms)
{
    std::unique_lock<std::mutex> lock(test_mutex);
    return test_changed.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                 [&] { return predicate(NativeRuntime::instance().stats()); });
}
extern "C" tdlua::receiver::RuntimeStats tdlua_native_test_stats()
{
    return NativeRuntime::instance().stats();
}
extern "C" Ledger::Stats tdlua_native_test_cleanup_stats()
{
    return NativeRuntime::instance().cleanupStats();
}
extern "C" int tdlua_native_test_control(int action)
{
    if (action == 10)
        return NativeRuntime::instance().waitForNoOwners() ? 1 : 0;
    std::unique_lock<std::mutex> lock(test_mutex);
    switch (action) {
    case 0:
        test_paused = true;
        test_entered = false;
        break;
    case 1:
        test_paused = false;
        test_changed.notify_all();
        break;
    case 2:
        return test_changed.wait_for(lock, std::chrono::seconds(2), [] { return test_entered; })
                   ? 1
                   : 0;
    case 3:
        test_hold_terminal.store(true);
        break;
    case 4:
        test_hold_terminal.store(false);
        break;
    case 5:
        test_fault_before.store(1);
        break;
    case 6:
        test_fault_after.store(1);
        break;
    case 7:
        cleanup_paused = true;
        cleanup_entered = false;
        break;
    case 8:
        cleanup_paused = false;
        test_changed.notify_all();
        break;
    case 9:
        return test_changed.wait_for(lock, std::chrono::seconds(3), [] { return cleanup_entered; })
                   ? 1
                   : 0;
    case 13:
        if (!test_changed.wait_for(lock, std::chrono::seconds(3), [] {
                return test_terminal_acks > test_waited_terminal_acks;
            }))
            return 0;
        ++test_waited_terminal_acks;
        return 1;
    case 14:
        test_waited_terminal_acks = test_terminal_acks;
        return 1;
    case 11:
        test_fault_create.store(1);
        break;
    case 12:
        test_fault_send.store(1);
        break;
    default:
        return 0;
    }
    return 1;
}
#endif
