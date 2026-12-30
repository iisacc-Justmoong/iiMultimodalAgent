#pragma once
#include "Harness.h"
#include <iiSDKCore/Runtime/ComputeRouter.h>
#include <atomic>
#include <map>

namespace ii::harness::detail {
/// One uncommitted effect. A nested change keeps the originating exchange across a suspension.
struct Action final {
    Review review;
    Grant grant;
    std::string receipt{};
    std::optional<Exchange> proposal{};
};
/// Per-mount data. Declaration order detaches Core observers before the session is released.
/// Host drives orchestration. Observe touches only the thread-safe Core endpoints, never the
/// conversation or its busy flag. All other requests require exclusive access to the conversation.
struct State final {
    runtime::Runtime& core;
    runtime::EventLoop& loop;
    Config config;
    std::unique_ptr<runtime::Session> session;
    runtime::ComputeRouter router{{.max_zones = 1, .max_scopes = 1, .max_targets = 1, .capacity = 1}};
    runtime::TaskToken monitor;
    std::atomic_flag busy{};
    std::map<std::string, Slot> installed;
    std::vector<Tool> tools;
    std::vector<Record> history;
    std::vector<Event> trace;
    std::optional<Action> action;
    Permit pending;
    std::vector<Control> controls;
    std::stop_token host_stop;
    std::uint64_t run = 0, revision = 0;
    std::size_t step = 0, bytes = 0;

    /// Acquire only resources local to this mount. Failed setup unwinds via Core RAII.
    State(runtime::Runtime& runtime, runtime::EventLoop& events, Config options);
};
/// Sample the target using Core's dirty-target index, independent of model activity.
Snapshot snapshot(State& state);
/// Evaluate static grants identically for the durable and in-memory registries.
Grant grantFor(const State& state, const std::string& name);
/// Validate one model decision against the effective catalog and last observation.
std::expected<Action, Status> prepare(const State& state, Call call);
/// Dispatch an already reviewed action. The only optional follow-up is a separate resize proposal.
std::expected<Reply, Status> dispatch(State& state, const Action& action, std::stop_token stop);
/// Rebuild at the start of a run. No slot can change while the run is suspended.
std::vector<Tool> catalog(const State& state);
/// Validate protocol text before exposing it to the host, model or a native plugin.
bool text_valid(std::string_view text);
} // namespace ii::harness::detail
