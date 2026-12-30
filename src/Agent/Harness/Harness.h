#pragma once
#include "Desktop.h"
#include <iiSDKCore/Runtime/Runtime.h>
#include <chrono>
#include <memory>
#include <map>
#include <optional>
#include <span>
#include <stop_token>
#include <variant>

namespace iiMultimodalAgent::agent::detail {
class MountedTools;
}

namespace ii::harness {
/// Inline host data. Binary media stays byte-exact. A resource is an opaque host reference.
enum class Kind {
    text,
    structured,
    image,
    audio,
    video,
    resource,
    pointer,
    keyboard,
    touch,
    runtime,
    application
};
/// Each input owns its complete MIME type and bytes until the conversation is reset.
struct Input final {
    Kind kind = Kind::text;
    std::string mime, data;
};
/// One immutable description is offered to the planner per enabled tool. Arguments are UTF-8.
struct Tool final {
    std::string name, description;
};
/// Decisions contain no principal, approval, PID, native function or privilege field.
struct Call final {
    std::string tool, argument;
};
/// Final text is committed to the same bounded history as the input and tool exchanges.
struct Answer final {
    std::string text;
};
using Decision = std::variant<Answer, Call>;

/// Ordered session evidence. A completed exchange binds one exact call to its untrusted result.
struct Exchange final {
    Call call;
    std::string result;
};
using Record = std::variant<std::vector<Input>, Exchange, Answer>;
/// Borrowed only for a synchronous model step. The stop token combines host and Core cancellation.
struct Turn final {
    std::uint64_t run;
    std::size_t step;
    std::span<const Record> history;
    std::span<const Tool> tools;
    std::stop_token stop;
};
using Model = std::function<Decision(const Turn&)>;

/// A read-only copy of Core counters. Samples count signal-driven deliveries, not queries.
struct Snapshot final {
    runtime::RuntimeStats stats;
    std::uint64_t samples;
    bool monitoring;
};
/// Stable numeric projection shared by native plugins, model observations and the Python API.
/// The state codes 0..3 represent running, draining, cancelling and stopped, respectively.
using Counters = std::map<std::string, std::uint64_t>;
[[nodiscard]] IIMULTIMODALAGENT_EXPORT Counters runtime_counters(const Snapshot& snapshot);
enum class Grant { deny, ask, allow };
enum class Access { none, read, control };
/// A plug-in receives only its own argument, cancellation and explicitly granted observations.
struct Invocation final {
    std::string argument;
    std::optional<Snapshot> snapshot;
    std::stop_token stop;
};
/// An optional resize is a proposal. A fresh host policy decision precedes any Core mutation.
struct Reply final {
    std::string text;
    std::optional<std::size_t> workers{};
    bool success = true;
};
/// A slot is installed by the trusted host. Callbacks run on the caller's thread outside Core locks.
struct Slot final {
    Tool tool;
    Grant grant = Grant::deny;
    Access access = Access::none;
    std::function<Reply(const Invocation&)> invoke;
};

/// A review includes the effective target and origin. The veto function can only narrow grants.
struct Review {
    Call call;
    std::string origin;
    Access access = Access::none;
    std::optional<Target> target;
    std::optional<Control> control;
};
/// Opaque identity is compared within the owning harness. It is never serialized into history.
struct Ticket;
using Permit = std::shared_ptr<const Ticket>;
struct Pending final : Review {
    Permit ticket;
};
/// A mount has one host, model, pinned application and permission set for its lifetime.
struct Config final {
    /// Leave empty for Engine::runMounted. A callback enables synchronous in-memory Start requests.
    Model model;
    Grant inspect = Grant::deny, resize = Grant::deny, observe = Grant::deny, act = Grant::deny;
    std::size_t max_workers = 0, max_steps = 16, max_bytes = 8 * 1024 * 1024, max_history = 256;
    std::chrono::nanoseconds coalesce = std::chrono::milliseconds(50);
    std::optional<Target> target;
    Desktop desktop;
    std::function<bool(const Review&)> authorize;
};
/// The host retains the stop_source and may request cancellation from any thread.
struct Start final {
    std::vector<Input> inputs;
    std::stop_token stop{};
};
/// Approval is single-use and bound to a stored call. No replacement argument is accepted.
struct Resolve final {
    Permit ticket;
    bool approve = false;
};
/// Remove a host-installed slot while idle. Caller-owned copies may extend the plugin lifetime.
struct Remove final {
    std::string name;
};
/// Abort a suspended run. Running callbacks use the stop source supplied with Start.
struct Cancel final {};
/// Discard conversation records while idle. Grants, tools and the monotonic run counter survive.
struct Reset final {};
/// Trusted host query. This does not disclose counters to any model or extension.
struct Observe final {};
using Request = std::variant<Start, Resolve, Cancel, Reset, Observe, Slot, Remove>;
enum class Status {
    ready,
    completed,
    waiting,
    denied,
    invalid,
    stale,
    busy,
    limit,
    cancelled,
    unavailable,
    failed
};
/// Trace entries deliberately omit prompts, arguments, process titles and response data.
enum class Phase { model, requested, approved, dispatch, result, finished };
struct Event final {
    std::uint64_t run;
    std::size_t step;
    Phase phase;
    std::string tool;
};
struct Result final {
    Status status;
    std::string text{};
    std::optional<Pending> pending{};
    std::optional<Snapshot> snapshot{};
    std::vector<Event> events{};
};

namespace detail {
struct State;
}

/// One conversation per mount. Runtime and its pumped loop must outlive this owner.
/// Construction claims a session and a signal slot or throws without taking over host shutdown.
/// Destroy only after all calls return. Observe can sample Core during a turn. Competing
/// conversation requests fail busy without waiting, including reentrant model and tool calls.
class IIMULTIMODALAGENT_EXPORT RuntimeMount final {
  public:
    RuntimeMount(runtime::Runtime& runtime, runtime::EventLoop& loop, Config config = {});
    ~RuntimeMount();
    RuntimeMount(const RuntimeMount&) = delete;
    RuntimeMount& operator=(const RuntimeMount&) = delete;
    /// The single entry point. Runs until final answer, approval, cancellation or a bounded failure.
    [[nodiscard]] Result execute(Request request);

  private:
    friend class iiMultimodalAgent::agent::detail::MountedTools;
    std::unique_ptr<detail::State> state_;
};
/// Source compatibility for hosts written before the merge. There is only one mount type.
using Harness = RuntimeMount;
} // namespace ii::harness
