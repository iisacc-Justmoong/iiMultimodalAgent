#pragma once
#include <string>
#include <memory>

#include <iiMultimodalAgent/agent/RuntimeMount.h>
#include <iiMultimodalAgent/agent/Tools.h>
#include <thread>

namespace iiMultimodalAgent::agent::detail {
/// Owns the exclusive lease for one foreground run. The reference gives temporary access to
/// native data only. Registries use weak references and cannot prolong execution authority.
class MountedTools final {
    const std::shared_ptr<RuntimeMount> owner_;
    std::optional<std::stop_callback<std::function<void()>>> onStop_;

  public:
    /// A plugin can suggest a worker count. Only a second, independent tool decision may apply it.
    struct Proposal {
        std::string source, id, count;
    };
    ii::harness::detail::State& state;
    const std::string sessionId, runId;
    const std::thread::id worker;
    const std::size_t maxSteps;
    std::optional<Proposal> pending, applying;

    /// Acquire or fail busy. The parent run receives Core shutdown through the linked token.
    MountedTools(std::shared_ptr<RuntimeMount> mount, std::string session, std::string run, CancellationToken token);
    /// Drop transient target identities before another run can borrow the mount.
    ~MountedTools();
    MountedTools(const MountedTools&) = delete;
    MountedTools& operator=(const MountedTools&) = delete;
};

/// Check Core lifetime at each turn boundary, including before a scheduled tool batch.
void checkMount(const MountedTools& lease);
/// Install before normal tool filtering, discovery, planning and permission decisions.
void installMountedTools(const std::shared_ptr<MountedTools>& lease, ToolRegistry& registry);
/// The engine supplies its own runner for the separate proposal, including decisions and hooks.
ToolResult settleProposal(MountedTools& lease, const ToolCall& original, ToolResult result,
                          const ToolRunner& runner, const ToolContext& context,
                          const EventCallback& callback);
} // namespace iiMultimodalAgent::agent::detail
