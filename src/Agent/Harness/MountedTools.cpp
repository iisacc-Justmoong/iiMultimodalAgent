#include <iiSDKCore/Runtime/Callbacks.h>
#include <thread>
#include <iiJson/Document.h>
#include <cstdint>
#include <chrono>
#include <memory>
#include <RequestId.h>
#include "MountedTools.h"
#include "State.h"
#include <condition_variable>
#include <mutex>
#include <utility>

namespace iiMultimodalAgent::agent::detail {
namespace h = ii::harness;
namespace {
/// iiLocalLLM cancellation is a linked atomic flag with no subscription interface.
/// Bridge it to a stop_token only while a potentially blocking native callback is alive.
/// A stopped watcher wakes immediately on completion. It never touches agent state.
class InvocationStop final {
    std::stop_source source;
    std::stop_callback<std::function<void()>> core;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::jthread watcher;

  public:
    InvocationStop(std::stop_token lifetime, CancellationToken cancel, bool blocking)
        : core(lifetime, [this] { source.request_stop(); }) {
        if (cancel.isCancelled())
            source.request_stop();
        if (blocking && !source.stop_requested())
            watcher = std::jthread([this, cancel](std::stop_token done) {
                std::unique_lock lock(mutex);
                while (!done.stop_requested() && !cancel.isCancelled())
                    changed.wait_for(lock, done, std::chrono::milliseconds(10),
                                     [&] { return cancel.isCancelled(); });
                if (cancel.isCancelled())
                    source.request_stop();
            });
    }
    std::stop_token token() const {
        return source.get_token();
    }
};

// Native diagnostics are finite categories. Never include raw slot exceptions or native handles.
[[noreturn]] void reject(h::Status code) {
    switch (code) {
    case h::Status::cancelled:
        throw Error(ErrorCode::Cancelled, "Native command cancelled");
    case h::Status::stale:
        throw Error(ErrorCode::InvalidArgument, "Native target changed");
    case h::Status::denied:
        throw Error(ErrorCode::Unauthorized, "Native command denied");
    case h::Status::invalid:
        throw Error(ErrorCode::InvalidArgument, "Invalid native command");
    case h::Status::limit:
        throw Error(ErrorCode::ResourceLimit, "Native command limit reached");
    case h::Status::unavailable:
        throw Error(ErrorCode::RuntimeUnavailable, "Native provider unavailable");
    default:
        throw Error(ErrorCode::RuntimeFailure, "Native command failed");
    }
}

void authorize(const h::detail::State& state, const h::detail::Action& action) {
    if (action.grant != h::Grant::allow && action.grant != h::Grant::ask)
        reject(h::Status::denied);
    if (state.config.authorize) {
        bool allowed = false;
        try {
            allowed = state.config.authorize(action.review);
        } catch (...) {
            reject(h::Status::denied);
        }
        if (!allowed)
            reject(h::Status::denied);
    }
}

// Attach the host-observed identity to the permission preview. Never accept a PID, native key
// or origin from the model, or include a native pointer in a model-visible tool description.
void preview(ToolDefinition& tool, const h::Review& review) {
    auto& data = tool.metadata;
    data["access"] = static_cast<int>(review.access);
    if (!review.origin.empty())
        data["origin"] = std::string(review.origin);
    if (review.target) {
        const auto& t = *review.target;
        data["target"] = ii::json::Object{{"pid", std::int64_t(t.pid)},
                                     {"birth", std::to_string(t.birth)},
                                     {"name", std::string(t.name)}};
    }
    if (review.control) {
        const auto& c = *review.control;
        data["control"] = ii::json::Object{{"role", std::string(c.role)},
                                      {"label", std::string(c.label)},
                                      {"verb", std::string(c.verb)}};
    }
}
} // namespace

// One mount admits exactly one run at a time. Holding this lease never locks a Core worker.
MountedTools::MountedTools(std::shared_ptr<RuntimeMount> mount, std::string session, std::string run,
                           CancellationToken token)
    : owner_(std::move(mount)), state(*owner_->state_), sessionId(std::move(session)), runId(std::move(run)),
      worker(std::this_thread::get_id()), maxSteps(state.config.max_steps) {
    if (state.busy.test_and_set())
        throw Error(ErrorCode::ModelInUse, "The native mount is in use");
    try {
        if (state.pending)
            throw Error(ErrorCode::ModelInUse, "The native mount is waiting for approval");
        onStop_.emplace(state.session->stop_token(), [token] { token.cancel(); });
        checkMount(*this);
        state.tools = h::detail::catalog(state);
        state.controls.clear();
    } catch (...) {
        state.busy.clear();
        throw;
    }
}
MountedTools::~MountedTools() {
    onStop_.reset();
    state.controls.clear();
    state.busy.clear();
}

void checkMount(const MountedTools& lease) {
    const auto& s = lease.state;
    if (s.session->stop_token().stop_requested() || !s.monitor.pending() ||
        s.loop.state() == ii::runtime::LoopState::stopped ||
        s.core.stats().state != ii::runtime::RuntimeState::running)
        reject(h::Status::cancelled);
}

namespace {
/// A tool copied by a hook, another session or a child must never inherit the original authority.
void verify(const MountedTools& lease, const ToolContext& c) {
    if (c.sessionId != lease.sessionId || c.runId != lease.runId || c.verificationAgent ||
        std::this_thread::get_id() != lease.worker)
        reject(h::Status::denied);
    c.cancellation.throwIfCancelled();
    checkMount(lease);
}

/// Prepare a single use invocation. The host receives its trusted target metadata before approval.
PreparedTool prepareMounted(const std::shared_ptr<MountedTools>& lease, const ToolDefinition& def,
                            const ii::json::Object& args, const ToolContext& context) {
    verify(*lease, context);
    auto& state = lease->state;
    auto argument = args["argument"].text();
    if (!h::detail::text_valid(argument))
        reject(h::Status::invalid);
    if (argument.size() > state.config.max_bytes)
        reject(h::Status::limit);
    auto action = h::detail::prepare(state, {def.name, std::move(argument)});
    if (!action)
        reject(action.error());
    if (lease->applying) {
        if (def.name != "runtime.resize" || args["argument"] != lease->applying->count)
            reject(h::Status::denied);
        action->review.origin = lease->applying->source;
    }
    if (action->receipt.size() > state.config.max_bytes)
        reject(h::Status::limit);
    authorize(state, *action);
    auto evaluated = def;
    preview(evaluated, action->review);
    // ToolRunner verifies the host policy and obtains an approval for this exact preview.
    // Single-use admission also protects host snapshots of PreparedTool from replay.
    return {std::move(evaluated),
            [weak = std::weak_ptr{lease}, context, action = std::move(*action),
             used = std::make_shared<std::atomic_flag>()]() -> ToolResult {
                auto self = weak.lock();
                if (!self || used->test_and_set())
                    reject(h::Status::stale);
                verify(*self, context);
                auto& state = self->state;
                authorize(state, action);
                const auto& call = action.review.call;
                InvocationStop stop(state.session->stop_token(), context.cancellation,
                                    !call.tool.starts_with("runtime."));
                verify(*self, context);
                auto reply = [&]() {
                    try {
                        return h::detail::dispatch(state, action, stop.token());
                    } catch (...) {
                        reject(h::Status::failed);
                    }
                }();
                context.cancellation.throwIfCancelled();
                if (!reply)
                    reject(reply.error());
                if (!reply->success || !h::detail::text_valid(reply->text))
                    reject(h::Status::failed);
                if (reply->text.size() > state.config.max_bytes)
                    reject(h::Status::limit);
                if (reply->workers) {
                    if (action.review.access != h::Access::control || self->applying)
                        reject(h::Status::denied);
                    auto next =
                        h::detail::prepare(state, {"runtime.resize", std::to_string(*reply->workers)});
                    if (!next)
                        reject(next.error());
                    // Reserve the newline and known Core receipt before requesting a
                    // second decision. A bounded result cannot justify a partial effect.
                    if (next->receipt.size() >= state.config.max_bytes - reply->text.size())
                        reject(h::Status::limit);
                    self->pending =
                        MountedTools::Proposal{std::string(call.tool), context.procedureToolCallId,
                                               std::string(next->review.call.argument)};
                }
                return {std::string(reply->text)};
            }};
}

} // namespace

void installMountedTools(const std::shared_ptr<MountedTools>& lease, ToolRegistry& registry) {
    auto& state = lease->state;
    for (const auto& descriptor : state.tools) {
        Tool tool;
        auto& def = tool.definition;
        def.name = std::string(descriptor.name);
        def.description = std::string(descriptor.description);
        def.inputSchema = {{"type", "object"},
                           {"required", ii::json::Array{"argument"}},
                           {"additionalProperties", false},
                           {"properties", ii::json::Object{{"argument", ii::json::Object{{"type", "string"}}}}}};
        def.readOnly =
            def.name == "runtime.inspect" || def.name == "runtime.queues" || def.name == "process.inspect";
        def.concurrencySafe = false;
        def.metadata = {{"source", "iisacc.runtime"}, {"iimagent.preserve_arguments", true}};
        tool.requiresPermission = h::detail::grantFor(state, descriptor.name) == h::Grant::ask;
        tool.prepare = [weak = std::weak_ptr{lease}, definition = def](const ii::json::Object& args,
                                                                       const ToolContext& context) {
            auto self = weak.lock();
            if (!self)
                reject(h::Status::stale);
            return prepareMounted(self, definition, args, context);
        };
        registry.add(std::move(tool));
    }
}

ToolResult settleProposal(MountedTools& lease, const ToolCall& original, ToolResult output,
                          const ToolRunner& runner, const ToolContext& context,
                          const EventCallback& callback) {
    // Concurrent read-only tools from other registries cannot create or consume a proposal.
    if (std::this_thread::get_id() != lease.worker || !lease.pending)
        return output;
    auto proposal = std::exchange(lease.pending, {});
    if (output.isError || proposal->source != original.name || proposal->id != original.id)
        return output;
    verify(lease, context);
    lease.applying = std::move(proposal);
    struct Clear final {
        std::optional<MountedTools::Proposal>& value;
        ~Clear() {
            value.reset();
        }
    } clear{lease.applying};
    ToolCall change{iiLocalLLM::detail::requestId(),
                    "runtime.resize",
                    {{"argument", lease.applying->count}}};
    auto child = context;
    child.decisionReceipt.reset();
    child.allowedTools.clear();
    auto result = runner.run(change, child, callback);
    if (result.isError || result.metadata["iilocal.decision_deferred"].flag())
        return result;
    output.text += '\n' + result.text;
    return output;
}
} // namespace iiMultimodalAgent::agent::detail
