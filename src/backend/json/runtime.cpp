#include "tdlua/backend/json/runtime.h"
#include "tdlua/backend/json/cleanup_metadata.h"
#include <cmath>
#include <iostream>
#include <limits>
#include <td/telegram/td_json_client.h>

#ifdef TDLUA_MEDIA_ENABLED
#include "rtc.h"
#endif

namespace {
using json = nlohmann::json;
namespace in = tdlua::internal;

std::uint64_t internalId(const json &value)
{
    if (!value.is_string()) return 0;
    const auto &text = value.get_ref<const std::string &>();
    if (text.empty() || text.size() > 20 || text.front() == '0') return 0;
    std::uint64_t id = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return 0;
        const unsigned digit = c - '0';
        if (id > (UINT64_MAX - digit) / 10) return 0;
        id = id * 10 + digit;
    }
    return in::isInternalId(id) ? id : 0;
}

void readText(const json &value, const char *key, std::size_t limit, in::Reply &reply)
{
    auto field = value.find(key);
    if (field == value.end() || !field->is_string()) return;
    const auto &text = field->get_ref<const std::string &>();
    if (text.size() <= limit) reply.text = text;
    else reply.kind = in::ReplyKind::Oversize;
}
std::uint64_t requestId(const json &value)
{
    const auto extra = value.find("@extra");
    if (extra == value.end() || !extra->is_object()) return 0;
    const auto internal = extra->find("__tdlua_internal_id");
    if (internal != extra->end()) return internalId(*internal);
    const auto request = extra->find("__tdlua_request_id");
    if (request == extra->end()) return 0;
    if (request->is_number_unsigned()) return request->get<std::uint64_t>();
    if (request->is_number_integer()) {
        const auto id = request->get<std::int64_t>();
        if (id > 0) return static_cast<std::uint64_t>(id);
    }
    return 0;
}
#ifdef TDLUA_TESTING
std::mutex test_mutex;
std::condition_variable test_changed;
bool test_paused = false, test_entered = false;
bool cleanup_paused = false, cleanup_entered = false;
std::uint64_t test_terminal_acks = 0, test_waited_terminal_acks = 0;
std::atomic<bool> test_hold_terminal{false};
std::atomic<int> test_fault_before{0}, test_fault_after{0};
std::atomic<int> test_fault_send{0};
JsonRuntime::Engine::Hooks testHooks()
{
    JsonRuntime::Engine::Hooks hooks;
    hooks.before_publish = [](const tdlua::receiver::Envelope<json> &) {
        if (test_fault_before.exchange(0))
            throw std::bad_alloc();
    };
    hooks.after_publish = [] {
        if (test_fault_after.exchange(0))
            throw std::bad_alloc();
    };
    return hooks;
}
#endif
class JsonSource final : public tdlua::receiver::Source<json>,
                         private tdlua::receiver::FailureCleanup::Transport {
  public:
    explicit JsonSource(std::shared_ptr<tdlua::receiver::FailureCleanup> lifecycle)
        : lifecycle_(std::move(lifecycle))
    {
    }
#ifdef TDLUA_TESTING
    void inject(tdlua::receiver::Envelope<json> item)
    {
        std::lock_guard<std::mutex> lock(test_mutex);
        injected_.push_back(std::move(item));
        test_changed.notify_all();
    }
#endif
    bool projectUpdate(const tdlua::receiver::Envelope<json> &item,
                       const in::Route &route, in::Update &update) const override
    {
        const auto &type = item.event_type;
        if (type == "updateOption") {
            update.kind = in::UpdateKind::Option;
            if (!route.wants(update.kind)) return false;
            const auto field = item.value.find("name");
            if (field == item.value.end() || !field->is_string()) return false;
            const auto &name = field->get_ref<const std::string &>();
            if (name.size() > 256) return false;
            update.name = name;
            return true;
        }
        if (type == "updateAuthorizationState")
            return route.wants(in::UpdateKind::Authorization);
        if (type == "updateCall" || type == "updateGroupCall") {
            update.kind = type == "updateCall" ? in::UpdateKind::Call : in::UpdateKind::GroupCall;
            if (!route.wants(update.kind)) return false;
            const auto field = item.value.find(type == "updateCall" ? "call" : "group_call");
            if (field == item.value.end() || !field->is_object()) return false;
            const auto id = field->find("id");
            if (id == field->end() || !id->is_number_integer()) return false;
            if (id->is_number_unsigned() && id->get<std::uint64_t>() > INT32_MAX) return false;
            update.local_id = id->get<std::int64_t>();
#ifdef TDLUA_MEDIA_ENABLED
            namespace rtc = tdlua::media::json_rtc;
            auto projected = std::make_shared<tdlua::media::RtcUpdate>();
            if (update.kind == in::UpdateKind::Call) projected->call = rtc::call(*field);
            else projected->group = rtc::group(*field);
            update.rtc = std::move(projected);
#endif
            return update.local_id > 0 && update.local_id <= INT32_MAX;
        }
#ifdef TDLUA_MEDIA_ENABLED
        if (type == "updateGroupCallParticipants") {
            namespace rtc = tdlua::media::json_rtc;
            update.kind = in::UpdateKind::GroupMembership;
            if (!route.wants(update.kind)) return false;
            update.local_id = rtc::number(item.value, "group_call_id");
            if (update.local_id <= 0 || update.local_id > INT32_MAX) return false;
            auto projected = std::make_shared<tdlua::media::RtcUpdate>();
            projected->members = rtc::members(rtc::field(item.value, "participant_user_ids"));
            update.rtc = std::move(projected);
            return true;
        }
        if (type == "updateNewCallSignalingData" || type == "updateGroupCallParticipant") {
            namespace rtc = tdlua::media::json_rtc;
            const bool signal = type == "updateNewCallSignalingData";
            update.kind = signal ? in::UpdateKind::CallSignal : in::UpdateKind::GroupParticipant;
            if (!route.wants(update.kind)) return false;
            update.local_id = rtc::number(item.value, signal ? "call_id" : "group_call_id");
            if (update.local_id <= 0 || update.local_id > INT32_MAX) return false;
            auto projected = std::make_shared<tdlua::media::RtcUpdate>();
            if (signal) projected->signal = rtc::decode(item.value, "data", tdlua::media::max_signal);
            else projected->participant = rtc::participant(rtc::field(item.value, "participant"));
            update.rtc = std::move(projected);
            return true;
        }
#endif
        return false;
    }

    in::Reply projectReply(const tdlua::receiver::Envelope<json> &item,
                           std::size_t limit) const override
    {
        in::Reply reply;
        const auto &type = item.event_type;
        if (type == "error") {
            reply.kind = in::ReplyKind::Error;
            reply.number = item.value.value("code", std::int64_t(0));
            readText(item.value, "message", limit, reply);
        } else if (type == "optionValueString") {
            reply.kind = in::ReplyKind::Text;
            readText(item.value, "value", limit, reply);
        } else if (type == "optionValueBoolean") {
            reply.kind = in::ReplyKind::Boolean;
            reply.number = item.value.value("value", false);
        } else if (type == "optionValueEmpty") {
            reply.kind = in::ReplyKind::Empty;
        } else if (type == "optionValueInteger") {
            const auto field = item.value.find("value");
            // int64 is a decimal string in the pinned TDLib JSON schema.
            if (field == item.value.end() || !field->is_string()) return reply;
            const auto &text = field->get_ref<const std::string &>();
            if (text.empty() || text.size() > 20 ||
                text.find_first_not_of("0123456789", text.front() == '-' ? 1 : 0) !=
                    std::string::npos)
                return reply;
            std::size_t length = 0;
            reply.number = std::stoll(text, &length);
            if (length == text.size()) reply.kind = in::ReplyKind::Integer;
        }
#ifdef TDLUA_MEDIA_ENABLED
        else if (type == "groupCallStreams") {
            namespace rtc = tdlua::media::json_rtc;
            reply.kind = in::ReplyKind::StreamEdge;
            const auto &streams = rtc::field(item.value, "streams");
            if (streams.is_array() && streams.size() <= 32)
                for (const auto &stream : streams) {
                    if (rtc::number(stream, "channel_id") != 1) continue;
                    const auto edge = rtc::number(stream, "time_offset");
                    if (edge > 2000 && edge < 9007199254740992LL)
                        reply.number = reply.number ? std::min(reply.number, edge) : edge;
                }
        } else if (type == "data") {
            reply.kind = in::ReplyKind::Bytes;
            const auto start = in::Waiter::Clock::now();
            reply.text = tdlua::media::json_rtc::decode(item.value, "data", limit);
            reply.decode_us = std::chrono::duration_cast<std::chrono::microseconds>(
                in::Waiter::Clock::now() - start).count();
        } else if (type == "user") {
            reply.kind = in::ReplyKind::Integer;
            reply.number = tdlua::media::json_rtc::number(item.value, "id");
        } else if (type == "groupCallInfo") {
            reply.kind = in::ReplyKind::GroupInfo;
            reply.number = tdlua::media::json_rtc::number(item.value, "group_call_id");
            reply.text = tdlua::media::json_rtc::text(item.value, "join_payload", limit);
        } else if (type == "ok") reply.kind = in::ReplyKind::Ok;
        else if (type == "callId") {
            reply.kind = in::ReplyKind::CallId;
            reply.number = tdlua::media::json_rtc::number(item.value, "id");
        } else if (type == "text") {
            reply.kind = in::ReplyKind::Text;
            readText(item.value, "text", limit, reply);
        } else if (type == "groupCall") {
            auto projected = std::make_shared<tdlua::media::RtcUpdate>();
            projected->group = tdlua::media::json_rtc::group(item.value);
            reply.kind = in::ReplyKind::Group;
            reply.rtc = std::move(projected);
        }
#endif
        return reply;
    }
    JsonRuntime::Engine *engine = nullptr;
    void terminalPublished(int id) override
    {
        lifecycle_->acknowledgeTerminal(id);
#ifdef TDLUA_TESTING
        std::lock_guard<std::mutex> lock(test_mutex);
        ++test_terminal_acks;
        test_changed.notify_all();
#endif
    }
    void cleanupAfterFailure(std::chrono::milliseconds timeout) noexcept override
    {
        // Failure remains public and irreversible. Only this original worker
        // consumes TDLib; VM detach joins it after this bounded cleanup attempt.
        try {
#ifdef TDLUA_TESTING
            {
                std::unique_lock<std::mutex> lock(test_mutex);
                cleanup_entered = true;
                test_changed.notify_all();
                test_changed.wait(lock, [] { return !cleanup_paused; });
            }
            held_.clear(); // owned test items, metadata was already observed
#endif
            lifecycle_->drain(*this, std::chrono::seconds(5), timeout);
            const auto status = lifecycle_->stats();
            if (status.phase != tdlua::receiver::FailureCleanup::Phase::Quiescent)
                std::cerr
                    << "tdlua: TDLib cleanup incomplete; process teardown is not proven safe\n";
        } catch (...) { /* no exception can escape the worker boundary */
        }
    }
    bool receive(std::chrono::milliseconds timeout, tdlua::receiver::Envelope<json> &item) override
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
                    lifecycle_->observe(item.client, item.terminal);
                return true;
            }
        }
        if (!test_hold_terminal.load() && !held_.empty()) {
            item = std::move(held_.front());
            held_.pop_front();
            return true;
        }
#endif
        const char *result = td_receive(timeout.count() / 1000.0);
        if (!result)
            return false;
        if (engine && engine->capturesInternalTiming())
            item.backend_received = in::Waiter::Clock::now();
        // Parse immediately. No TDLib pointer survives this call or the next receive.
        try {
            item.value = json::parse(result);
        } catch (const std::bad_alloc &) {
            // The result has already left TDLib. Try to preserve terminal
            // evidence even if ownership conversion failed. Failure remains OOM.
            try {
                const auto metadata = tdlua::receiver::JsonCleanupMetadata::read(result);
                lifecycle_->observe(metadata.client, metadata.terminal);
            } catch (...) { /* true OOM can still make quiescence unprovable */
            }
            throw;
        }
        item.client = item.value.at("@client_id").get<int>();
        item.value.erase("@client_id");
        item.request_id = requestId(item.value);
        item.event_type = item.value.value("@type", std::string());
        const auto type = item.value.find("@type");
        if (type != item.value.end() && *type == "updateAuthorizationState") {
            const auto &auth = item.value.at("authorization_state");
            item.terminal = auth.value("@type", std::string()) == "authorizationStateClosed";
        }
        if (!in::isInternalId(item.request_id) ||
            (engine && engine->expectsInternalReply(item.client, item.request_id)))
            lifecycle_->observe(item.client, item.terminal);
#ifdef TDLUA_TESTING
        if (item.terminal && test_hold_terminal.load()) {
            held_.push_back(std::move(item));
            return false; // explicit test-only holding queue, not a drop
        }
#endif
        return true;
    }

  private:
    void close(int client) override
    {
        td_send(client, "{\"@type\":\"close\"}");
    }
    tdlua::receiver::FailureCleanup::Event receive(std::chrono::milliseconds timeout) override
    {
        const char *payload = td_receive(timeout.count() / 1000.0);
        tdlua::receiver::FailureCleanup::Event event;
        if (!payload)
            return event;
        // Read only owned scalar metadata before the next receive; no DOM.
        return tdlua::receiver::JsonCleanupMetadata::read(payload);
    }
    void terminal(int client) override
    {
        engine->cleanupTerminal(client);
    }
    std::shared_ptr<tdlua::receiver::FailureCleanup> lifecycle_;
#ifdef TDLUA_TESTING
    std::deque<tdlua::receiver::Envelope<json>> held_;
    std::deque<tdlua::receiver::Envelope<json>> injected_;
#endif
};

} // namespace

JsonRuntime &JsonRuntime::instance()
{
    // Persist TDLib source/tombstones beyond lua_close and loader handle release.
    // NODELETE guarantees code residency. No atexit ordering promise is made.
    static JsonRuntime *runtime = new JsonRuntime();
    return *runtime;
}
namespace {
std::chrono::milliseconds workerTimeout()
{
#ifdef TDLUA_TESTING
    // Benchmark-only override. Production builds always use 100 ms and the
    // environment variable is not compiled.
    if (const char *value = std::getenv("TDLUA_TEST_WORKER_TIMEOUT_MS")) {
        try {
            const int milliseconds = std::stoi(value);
            if (milliseconds > 0)
                return std::chrono::milliseconds(milliseconds);
        } catch (...) {
        }
    }
#endif
    return std::chrono::milliseconds(100);
}
} // namespace

JsonRuntime::JsonRuntime()
    : lifecycle_(std::make_shared<tdlua::receiver::FailureCleanup>()),
      source_(std::make_shared<JsonSource>(lifecycle_)),
      engine_(source_, workerTimeout()
#ifdef TDLUA_TESTING
                           ,
              testHooks()
#endif
      ),
      hub_(std::make_shared<tdlua::receiver::ReadinessHub<json>>())
{
    engine_.setReadinessSink(hub_);
    static_cast<JsonSource *>(source_.get())->engine = &engine_;
}
std::uint64_t JsonRuntime::attachVm()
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
void JsonRuntime::detachVm(std::uint64_t owner)
{
    engine_.detachOwner(owner);
    hub_->detachOwner(owner);
}

std::int32_t JsonRuntime::createClient(std::uint64_t owner)
{
    int reserved_id = 0;
    try {
        auto registration = engine_.createClient(owner, [this, &reserved_id] {
#ifdef TDLUA_TESTING
            tdlua_json_test_creation_stage(0);
#endif
            reserved_id = td_create_client_id();
#ifdef TDLUA_TESTING
            tdlua_json_test_creation_stage(1);
#endif
            lifecycle_->registerClient(reserved_id);
#ifdef TDLUA_TESTING
            tdlua_json_test_creation_stage(2);
#endif
            return reserved_id;
        });
#ifdef TDLUA_TESTING
        tdlua_json_test_creation_stage(3);
#endif
        // Bind before publishing the facade. On failure the catch below
        // retires the reserved identity, so the receiver never keeps a client
        // without backend state.
        hub_->bindClient(owner, registration.first, registration.second);
        std::lock_guard<std::mutex> lock(mutex_);
        clients_.emplace(registration.first, registration.second);
        return registration.first;
    } catch (...) {
        // The engine's lock has unwound, even if its registration never returned.
        // No send can have occurred for this unpublished client. Retirement does
        // not allocate or send close, and preserves exact identity history.
        if (reserved_id != 0) {
            // Keep the original construction exception, including on exceptional
            // host mutex failures; attempt each independent cleanup step.
            try {
                lifecycle_->retireUnused(reserved_id);
            } catch (...) {
            }
            try {
                engine_.cleanupTerminal(reserved_id);
            } catch (...) {
            }
            try {
                engine_.forget(reserved_id);
            } catch (...) {
            }
        }
        throw;
    }
}
void JsonRuntime::send(std::int32_t client, const json &request,
                      tdlua::ResponseClass response_class)
{
#ifdef TDLUA_TESTING
    if (test_fault_send.exchange(0)) throw std::bad_alloc();
#endif
    const std::string type = request.value("@type", std::string());
    const bool close = type == "close" || type == "destroy";
    const std::uint64_t request_id = requestId(request);
    if (close) {
        try {
            engine_.checkHealthy();
        } catch (const std::runtime_error &) {
            return;
        }
    } else
        engine_.checkHealthy();
    const std::string data = request.dump();
    if (!engine_.admitSend(*lifecycle_, client, close, request_id, response_class))
        return;
    try {
        td_send(client, data.c_str());
    } catch (...) {
        lifecycle_->endSend(client, close, false);
        engine_.endSend(client, close, request_id, false);
        throw;
    }
    lifecycle_->endSend(client, close, true);
    engine_.endSend(client, close, request_id, true);
}
std::shared_ptr<in::Waiter> JsonRuntime::sendInternal(
    int client, const std::shared_ptr<in::Route> &route, const in::Route::Resource &resource,
    in::Lane lane, const in::GetOption &request, std::size_t reply_limit,
    in::Route::Continuation continuation)
{
    return engine_.sendInternal(*lifecycle_, client, route, resource, lane,
        {request.name.size(), reply_limit}, std::move(continuation),
        [&](std::uint64_t id) {
            const auto data = std::make_shared<const std::string>(
                json{{"@type", "getOption"}, {"name", request.name},
                     {"@extra", {{"__tdlua_internal_id", std::to_string(id)}}}}.dump());
            return [client, data] { td_send(client, data->c_str()); };
        });
}

#ifdef TDLUA_MEDIA_ENABLED
std::shared_ptr<in::Waiter> JsonRuntime::sendRtc(
    int client, const std::shared_ptr<in::Route> &route, const in::Route::Resource &resource,
    const tdlua::media::RtcRequest &request, std::size_t limit, in::Route::Continuation continuation)
{
    return engine_.sendInternal(*lifecycle_, client, route, resource, request.broadcast() ? in::Lane::Broadcast :
        request.crypto() ? in::Lane::Crypto : in::Lane::Control,
        {request.charge(), limit}, std::move(continuation), [&](std::uint64_t id) {
            auto value = tdlua::media::json_rtc::request(request);
            value["@extra"] = {{"__tdlua_internal_id", std::to_string(id)}};
            auto data = std::make_shared<const std::string>(value.dump());
            return [client, data] { td_send(client, data->c_str()); };
        });
}
#endif

json JsonRuntime::execute(const json &request)
{
    engine_.checkHealthy();
    const std::string data = request.dump();
    const char *result = td_execute(data.c_str());
    if (!result)
        return nullptr;
    try {
        return json::parse(result);
    } catch (const json::parse_error &error) {
        // Preserve the v0.4 synchronous execute conversion contract. Worker
        // conversion failures instead become the terminal receiver error.
        std::cerr << "[TDCLIENT execute] JSON parse error " << error.what() << '\n';
        return nullptr;
    }
}
json JsonRuntime::receive(
    std::int32_t client, double timeout,
    std::shared_ptr<tdlua::receiver::GenericTicket> *ticket)
{
    std::shared_ptr<Box> box;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = clients_.find(client);
        if (found == clients_.end())
            return nullptr;
        box = found->second;
    }
    tdlua::receiver::Envelope<json> item;
    const auto status = engine_.receiveMailbox(client, *box, timeout, item);
    // Zero timeout never coordinates a join or calls the source.
    if (status == tdlua::receiver::Pop::Failed)
        throw std::runtime_error(tdlua::receiver::failureMessage(box->failure()));
    if (status == tdlua::receiver::Pop::Item) {
        if (ticket) *ticket = std::move(item.generic_ticket);
        return std::move(item.value);
    }
    return nullptr;
}
bool JsonRuntime::scheduleDisposal(std::int32_t client)
{
    return engine_.scheduleDisposal(client, [this, client] {
        send(client, {{"@type", "close"}});
    });
}
bool JsonRuntime::retireReserved(std::int32_t client)
{
    if (!lifecycle_->retireReserved(client))
        return false;
    // No actor or receive item can exist for an identity never materialized.
    engine_.cleanupTerminal(client);
    forget(client);
    return true;
}
void JsonRuntime::rejectShutdown(std::int32_t client)
{
    lifecycle_->rejectShutdown(client);
}
void JsonRuntime::forget(std::int32_t client, bool timed_out)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clients_.erase(client);
    }
    engine_.forget(client, timed_out);
}
#ifdef TDLUA_TESTING
// C-callable fake source for the host C ABI test and the external event-loop
// proof of concept. Mirrors tdlua_native_test_inject: the update is built
// inside the module so a C host never constructs C++ values.
extern "C" void tdlua_json_test_inject(int client, int value, int terminal)
{
    nlohmann::json update;
    if (terminal) {
        update = {{"@type", "updateAuthorizationState"},
                  {"authorization_state",
                   {{"@type", "authorizationStateClosed"}}}};
    } else {
        update = {{"@type", "updateOption"},
                  {"name", "tdlua_probe"},
                  {"value",
                   {{"@type", "optionValueString"},
                    {"value", std::to_string(value)}}}};
    }
    JsonRuntime::instance().injectReceivedForTesting(client, std::move(update));
}
extern "C" tdlua::receiver::RuntimeStats tdlua_json_test_stats()
{
    return JsonRuntime::instance().stats();
}
extern "C" tdlua::receiver::FailureCleanup::Stats tdlua_json_test_cleanup_stats()
{
    return JsonRuntime::instance().cleanupStats();
}
extern "C" int tdlua_json_test_control(int action)
{
    if (action == 10)
        return JsonRuntime::instance().waitForNoOwners() ? 1 : 0;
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
    case 12:
        test_fault_send.store(1);
        break;
    default:
        return 0;
    }
    return 1;
}
void JsonRuntime::replaceWithFake(std::int32_t client)
{
    const bool unsent = !lifecycle_->materialized(client);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clients_.erase(client);
    }
    if (unsent) {
        lifecycle_->retireUnused(client);
        engine_.discardUnmaterializedClient(client);
    } else {
        send(client, json{{"@type", "close"}});
        engine_.forget(client);
    }
}
void JsonRuntime::injectReceivedForTesting(std::int32_t client, json value)
{
    tdlua::receiver::Envelope<json> item;
    item.client = client;
    item.event_type = value.value("@type", std::string());
    item.request_id = requestId(value);
    if (item.event_type == "updateAuthorizationState") {
        const auto auth = value.find("authorization_state");
        item.terminal = auth != value.end() && auth->is_object() &&
            auth->value("@type", std::string()) == "authorizationStateClosed";
    }
    item.value = std::move(value);
    static_cast<JsonSource *>(source_.get())->inject(std::move(item));
}
#endif

#ifdef TDLUA_TESTING
namespace {
thread_local void (*creation_hook)(int) = nullptr;
}
void tdlua_json_test_creation_stage(int stage)
{
    if (creation_hook)
        creation_hook(stage);
}
extern "C" void tdlua_json_test_creation_hook(void (*hook)(int))
{
    creation_hook = hook;
}
extern "C" std::size_t tdlua_json_test_client_registry_size()
{
    return JsonRuntime::instance().testClientRegistrySize();
}
#endif
