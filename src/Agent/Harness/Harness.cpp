#include "State.h"
#include "../Runtime/TurnLoop.h"
#include <iiSDKCore/Core/Text/Utf8.h>
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace ii::harness {
// Each approval owns a unique allocation until its last trusted copy is released.
struct Ticket final {};

Counters runtime_counters(const Snapshot& view) {
    const auto& s = view.stats;
    return {{"workers", s.workers},
            {"capacity", s.capacity},
            {"queues", s.queues},
            {"high_watermark", s.high_watermark},
            {"pending", s.pending},
            {"active", s.active},
            {"submitted", s.submitted},
            {"executed", s.executed},
            {"cancelled", s.cancelled},
            {"rejected", s.rejected},
            {"failed", s.failed},
            {"samples", view.samples},
            {"state", static_cast<std::uint64_t>(s.state)},
            {"monitoring", view.monitoring ? 1u : 0u}};
}

namespace detail {

State::State(runtime::Runtime& runtime, runtime::EventLoop& events, Config options)
    : core(runtime), loop(events), config(std::move(options)), session(core.create_session()) {
    if (!config.max_steps || !config.max_bytes || config.max_history < 2 || config.coalesce.count() <= 0 ||
        (config.target && (!config.target->pid || !config.target->birth || config.target->name.empty() ||
                           !text_valid(config.target->name) || !config.desktop.probe)))
        throw std::invalid_argument("invalid harness configuration");
    auto zone = router.add_zone({.name = "agent"});
    if (!zone || !router.add_target(core, *zone))
        throw std::runtime_error("Core target unavailable");
    auto observer =
        router.start_monitoring(loop, std::chrono::ceil<runtime::Clock::duration>(config.coalesce));
    if (!observer)
        throw std::runtime_error("Core monitor unavailable");
    monitor = observer.token;
}

Snapshot snapshot(State& state) {
    const auto value = state.router.monitor();
    return {value.targets.at(0).runtime, value.monitor_samples,
            state.monitor.pending() && state.loop.state() == runtime::LoopState::ready};
}

bool text_valid(std::string_view text) {
    return text.find('\0') == std::string_view::npos && core::valid_utf8(text);
}

namespace {
// Only a named host route may supply a handler. Keep builtin namespaces reserved.
bool valid_slot(const Slot& slot) {
    const auto& name = slot.tool.name;
    return slot.invoke && !name.empty() && name.size() <= 96 && !name.starts_with("runtime.") &&
           !name.starts_with("process.") && !slot.tool.description.empty() &&
           slot.tool.description.size() <= 2048 && text_valid(slot.tool.description) &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") ==
               std::string::npos &&
           (slot.access == Access::none || slot.access == Access::read || slot.access == Access::control) &&
           (slot.grant == Grant::deny || slot.grant == Grant::ask || slot.grant == Grant::allow);
}

// Append only complete records. A failed reservation never wraps the aggregate byte count.
bool fits(const State& state, std::initializer_list<std::size_t> sizes) {
    if (state.history.size() >= state.config.max_history)
        return false;
    auto remaining = state.config.max_bytes - state.bytes;
    for (auto size : sizes) {
        if (size > remaining)
            return false;
        remaining -= size;
    }
    return true;
}

// Known-effect receipts must fit before asking the host or modifying Core/the desktop.
// A third-party result is bounded again after the call since its size is not known in advance.
bool room_for_action(const State& state, const Action& action) {
    const auto& call = action.proposal ? action.proposal->call : action.review.call;
    return fits(state, {call.tool.size(), call.argument.size(), action.receipt.size(),
                        action.proposal ? action.proposal->result.size() : 0, action.proposal ? 1u : 0u});
}

// Preserve all media inline. No URI resolution, device hooks or text interpretation at ingestion.
Status ingest(State& state, const Start& start) {
    if (start.inputs.empty() || start.inputs.size() > 64)
        return Status::invalid;
    std::size_t total = 0;
    for (const auto& item : start.inputs) {
        if (item.mime.empty() || item.mime.size() > 128 || !text_valid(item.mime) || item.data.empty() ||
            item.kind < Kind::text || item.kind > Kind::application)
            return Status::invalid;
        if (item.mime.size() > state.config.max_bytes - total)
            return Status::limit;
        total += item.mime.size();
        if (item.data.size() > state.config.max_bytes - total)
            return Status::limit;
        total += item.data.size();
        if (item.kind != Kind::image && item.kind != Kind::audio && item.kind != Kind::video &&
            !text_valid(item.data))
            return Status::invalid;
    }
    if (!fits(state, {total}))
        return Status::limit;
    state.bytes += total;
    return Status::ready;
}

// Transfer each trace fragment to the caller exactly once, excluding untrusted bytes.
void emit(State& state, Phase phase, std::string tool = {}) {
    state.trace.push_back({state.run, state.step, phase, std::move(tool)});
}

// Invalidate tickets and ephemeral process identities on every terminal path.
Result finish(State& state, Status status, std::string text = {}) {
    state.pending.reset();
    state.action.reset();
    state.controls.clear();
    state.host_stop = {};
    emit(state, Phase::finished);
    return {status, std::move(text), {}, {}, std::exchange(state.trace, {})};
}

// Refuse to continue after the host shuts down either endpoint. No new worker is started.
bool stopped(const State& state, std::stop_token token) {
    return token.stop_requested() || !state.monitor.pending() ||
           state.loop.state() == runtime::LoopState::stopped ||
           state.core.stats().state != runtime::RuntimeState::running;
}

// A synchronous turn driver. Callbacks borrow data only until return and can cooperate with stop.
// A paused run stores the exact normalized action, never a continuation supplied by the model.
Result drive(State& state, bool approved) {
    std::stop_source cancellation;
    auto request = [&] { cancellation.request_stop(); };
    std::stop_callback host(state.host_stop, request);
    std::stop_callback core(state.session->stop_token(), request);
    const auto stop = cancellation.get_token();
    namespace loop = iiMultimodalAgent::agent::detail;
    auto cancelled = [&]() -> std::optional<Result> {
        if (stopped(state, stop))
            return finish(state, Status::cancelled);
        return {};
    };
    auto generate = [&](std::size_t) -> loop::Transition<Result> {
        if (state.history.size() >= state.config.max_history)
            return finish(state, Status::limit);
        emit(state, Phase::model);
        auto decision = state.config.model({state.run, state.step, state.history, state.tools, stop});
        if (stopped(state, stop))
            return finish(state, Status::cancelled);
        if (auto* answer = std::get_if<Answer>(&decision)) {
            if (!text_valid(answer->text))
                return finish(state, Status::invalid);
            if (!fits(state, {answer->text.size()}))
                return finish(state, Status::limit);
            state.bytes += answer->text.size();
            state.history.emplace_back(*answer);
            return finish(state, Status::completed, std::move(answer->text));
        }
        auto call = std::get<Call>(std::move(decision));
        if (call.tool.size() > 96 || !fits(state, {call.tool.size(), call.argument.size()}))
            return finish(state, Status::limit);
        if (!text_valid(call.tool) || !text_valid(call.argument))
            return finish(state, Status::invalid);
        auto prepared = prepare(state, std::move(call));
        if (!prepared)
            return finish(state, prepared.error());
        state.action = std::move(*prepared);
        return loop::Next::tools;
    };
    auto execute = [&](std::size_t) -> loop::Transition<Result> {
        const auto& action = *state.action;
        const auto& review = action.review;
        if (!room_for_action(state, action))
            return finish(state, Status::limit);
        if ((action.grant != Grant::allow && action.grant != Grant::ask) ||
            (state.config.authorize && !state.config.authorize(review)))
            return finish(state, Status::denied);
        if (stopped(state, stop))
            return finish(state, Status::cancelled);
        if (action.grant == Grant::ask && !approved) {
            state.pending = std::make_shared<Ticket>();
            emit(state, Phase::requested, review.call.tool);
            return Result{
                Status::waiting, {}, Pending{review, state.pending}, {}, std::exchange(state.trace, {})};
        }
        if (approved)
            emit(state, Phase::approved, review.call.tool);
        approved = false;
        emit(state, Phase::dispatch, review.call.tool);
        auto reply = dispatch(state, action, stop);
        if (!reply)
            return finish(state, reply.error());
        emit(state, Phase::result, review.call.tool);
        if (stopped(state, stop))
            return finish(state, Status::cancelled);
        if (!reply->success || !text_valid(reply->text))
            return finish(state, Status::failed);
        if (reply->text.size() > state.config.max_bytes - state.bytes)
            return finish(state, Status::limit);
        if (reply->workers) {
            if (review.access != Access::control || review.call.tool == "runtime.resize")
                return finish(state, Status::denied);
            auto next = prepare(state, {"runtime.resize", std::to_string(*reply->workers)});
            if (!next)
                return finish(state, next.error());
            next->review.origin = review.call.tool;
            next->proposal = Exchange{review.call, std::move(reply->text)};
            state.action = std::move(*next);
            return loop::Next::tools;
        }
        auto exchange = action.proposal ? std::move(*state.action->proposal) : Exchange{review.call, {}};
        if (action.proposal)
            exchange.result += "\n";
        exchange.result += reply->text;
        if (!fits(state, {exchange.call.tool.size(), exchange.call.argument.size(), exchange.result.size()}))
            return finish(state, Status::limit);
        state.bytes += exchange.call.tool.size() + exchange.call.argument.size() + exchange.result.size();
        state.history.emplace_back(std::move(exchange));
        state.action.reset();
        return loop::Next::model;
    };
    return loop::runTurns<Result>(
        state.step, state.config.max_steps, state.action ? loop::Next::tools : loop::Next::model, cancelled,
        [&] { return finish(state, Status::limit); }, generate, execute);
}

// Configuration changes are atomic with respect to approvals. No transcript restores a grant.
Result handle(State& state, Request request) {
    if (auto* resolve = std::get_if<Resolve>(&request)) {
        if (!state.pending || resolve->ticket != state.pending)
            return {Status::stale};
        state.pending.reset();
        return resolve->approve ? drive(state, true) : finish(state, Status::denied);
    }
    if (std::holds_alternative<Cancel>(request))
        return state.pending ? finish(state, Status::cancelled) : Result{Status::stale};
    if (state.pending)
        return {Status::busy};
    if (std::holds_alternative<Reset>(request)) {
        state.bytes = 0;
        state.history.clear();
        return {Status::ready};
    }
    if (auto* slot = std::get_if<Slot>(&request)) {
        if (!valid_slot(*slot) || state.installed.contains(slot->tool.name))
            return {Status::invalid};
        if (state.installed.size() >= 128)
            return {Status::limit};
        auto name = slot->tool.name;
        state.installed.emplace(std::move(name), std::move(*slot));
        return {Status::ready};
    }
    if (auto* remove = std::get_if<Remove>(&request))
        return {state.installed.erase(remove->name) ? Status::ready : Status::invalid};
    if (!state.config.model)
        return {Status::unavailable};
    auto& start = std::get<Start>(request);
    if (stopped(state, start.stop))
        return {Status::cancelled};
    if (auto status = ingest(state, start); status != Status::ready)
        return {status};
    state.history.emplace_back(std::move(start.inputs));
    state.host_stop = start.stop;
    state.tools = catalog(state);
    ++state.run;
    state.step = 0;
    return drive(state, false);
}
} // namespace
} // namespace detail

RuntimeMount::RuntimeMount(runtime::Runtime& runtime, runtime::EventLoop& loop, Config config)
    : state_(std::make_unique<detail::State>(runtime, loop, std::move(config))) {}
RuntimeMount::~RuntimeMount() = default;

// Reentrant model/plugin calls cannot consume a ticket or modify a live slot.
Result RuntimeMount::execute(Request request) {
    auto& state = *state_;
    // Sampling uses Core's own synchronization. A failed host read must never abort a live run.
    if (std::holds_alternative<Observe>(request)) {
        try {
            return {Status::ready, {}, {}, detail::snapshot(state)};
        } catch (...) {
            return {Status::failed};
        }
    }
    if (state.busy.test_and_set())
        return {Status::busy};
    struct Release final {
        std::atomic_flag& flag;
        ~Release() {
            flag.clear();
        }
    } release{state.busy};
    try {
        return detail::handle(state, std::move(request));
    } catch (...) {
        return detail::finish(state,
                              state.host_stop.stop_requested() || state.session->stop_token().stop_requested()
                                  ? Status::cancelled
                                  : Status::failed);
    }
}
} // namespace ii::harness
