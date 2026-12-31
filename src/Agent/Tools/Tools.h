#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <memory>

#include <iiMultimodalAgent/agent/Types.h>
#include <optional>

namespace iiMultimodalAgent::agent {

struct PreparedTool {
    ToolDefinition definition; // Same identity/schemas; exact permission preview for this invocation.
    std::function<ToolResult()> execute; // Executes the snapshot whose preview was checked.
};
struct Tool {
    ToolDefinition definition;
    std::function<ToolResult(const ii::json::Object&, const ToolContext&)> execute;
    std::function<void(const ii::json::Object&, const ToolContext&)> validate;
    std::function<bool(const ii::json::Object&)> canRunConcurrently;
    // Runs after input-changing hooks, before permission. Repeated if an approval
    // changes input or permissions. Must have no execution side effects.
    std::function<PreparedTool(const ii::json::Object&, const ToolContext&)> prepare;
    // Optional trusted host lifecycle operation; never exported in tool schemas
    // or dispatchable by a model/MCP caller. Install on one control per owner.
    std::function<ii::json::Array(const std::string&,const std::string&,const CancellationToken&)> transferSession;
    bool completesRun = false; // Host-only successful completion tool; a serial barrier, never parsed from model/MCP metadata.
    bool isMcp = false; // Trusted imported-tool identity; never inferred from its name or wire metadata.
    bool requiresPermission = false; // Force the existing request channel even under a default Allow/bypass mode.
    // Native Read captures observations without file contents. The returned
    // host-only closure installs an isolated complete/partial read-state copy.
    std::function<std::function<void(const ToolContext&)>(const ToolContext&)> captureReadState;
    std::function<void(const ToolContext&)> clearReadState;
};
class IIMULTIMODALAGENT_EXPORT ToolRegistry {
public:
    ToolRegistry();
    ~ToolRegistry();
    ToolRegistry(const ToolRegistry&) = delete;
    ToolRegistry& operator=(const ToolRegistry&) = delete;
    void add(Tool tool);
    void remove(const std::string& name);
    // Validate first, then atomically replace an owned set. Collisions with
    // retained tools leave the registry unchanged. Existing snapshots survive.
    void replace(const std::vector<std::string>& removeNames, std::vector<Tool> additions);
    std::vector<ToolDefinition> definitions(bool includeDeferred = true) const;
    Tool get(const std::string& name) const;
    // Freeze definitions, validators and handlers together for one model/tool turn.
    std::shared_ptr<ToolRegistry> snapshot() const;
    void validateInput(const std::string& name, const ii::json::Object& arguments) const;
    void validateOutput(const std::string& name, const ii::json::Object& output) const;
private:
    friend class ToolRunner;
    struct Entry;
    std::shared_ptr<const Entry> resolve(const std::string& name) const;
    class Impl;
    std::unique_ptr<Impl> d;
};

enum class PermissionBehavior { Allow, Deny, Ask };
struct PermissionDecision {
    PermissionBehavior behavior = PermissionBehavior::Ask;
    std::string reason;
    ii::json::Array suggestions; // Host-supplied PermissionUpdate candidates, never grants by themselves.
};
struct PermissionRule {
    std::string toolPattern;
    PermissionBehavior behavior = PermissionBehavior::Ask;
    std::string source, rootDirectory, homeDirectory;
    bool settingsSyntax = false; // Source-rooted gitignore file patterns; native rules retain their existing syntax.
};
class IIMULTIMODALAGENT_EXPORT PermissionPolicy {
public:
    virtual ~PermissionPolicy() = default;
    virtual PermissionDecision decide(const ToolDefinition&, const ii::json::Object&, const ToolContext&) const = 0;
    virtual ii::json::Object describe(const ToolContext&) const { return {{"provider","custom"},{"inspection_supported",false}}; }
    virtual std::vector<std::string> workingDirectories(const ToolContext&) const;
    // Trusted host operations; no model/wire authority is implied. Immutable
    // policies reject updates. Inheritance must not call back into the Engine.
    virtual void applyUpdates(const ii::json::Array&,const ToolContext&) const;
    virtual void inheritSession(const ToolContext&,const ToolContext&) const {}
    virtual void forgetSession(const ToolContext&) const {}
};
class IIMULTIMODALAGENT_EXPORT RulePolicy final : public PermissionPolicy {
public:
    explicit RulePolicy(PermissionMode mode = PermissionMode::Default, std::vector<PermissionRule> rules = {});
    PermissionDecision decide(const ToolDefinition&, const ii::json::Object&, const ToolContext&) const override;
    ii::json::Object describe(const ToolContext&) const override;
private:
    PermissionMode mode_;
    std::vector<PermissionRule> rules_;
};
enum class HookKind { BeforeModel, AfterModel, BeforeTool, AfterTool, Stop, BeforeCompact, AfterCompact,
    TaskCreated, TaskCompleted, SubagentStart, SubagentStop, UserPromptSubmit, SessionStart, SessionEnd,
    PermissionRequest }; // Task lifecycle callbacks veto before the transaction commits.
struct PermissionResponse {
    PermissionBehavior behavior = PermissionBehavior::Deny; // Only Allow or Deny; Ask is invalid here.
    std::string message;
    std::optional<ii::json::Object> updatedArguments; // Allow only; revalidated and re-prepared before execution.
    ii::json::Array updatedPermissions; // Allow only; requires a trusted host update handler.
    bool interrupt = false; // Deny only; cancels the owning run as well as rejecting this tool.
};
struct AgentHookRequest {
    std::string prompt, model, workingDirectory;
    int maxTokens=1024, maxInputBytes=1024*1024, maxOutputBytes=1024*1024;
};
struct AgentHookReply {
    ii::json::Object decision; // Empty when the bounded verifier did not produce a result.
    Usage usage;
    std::string agentId;
    int assistantMessages=0, toolCalls=0;
    std::vector<std::string> toolsUsed; // Distinct actually started tool names, without arguments or observations.
};
struct HookInput;
using AgentHookExecutor=std::function<AgentHookReply(const AgentHookRequest&,const HookInput&,const CancellationToken&)>;
struct ModelHookContext {
    std::shared_ptr<Model> model;
    std::string modelName;
    std::shared_ptr<const Session> session; // Host snapshot; never loaded by re-entering a leased Engine session.
    std::vector<ToolDefinition> tools;
    std::shared_ptr<ToolRegistry> registry;
    std::shared_ptr<const PermissionPolicy> policy;
    ToolContext executionContext;
    AgentHookExecutor agentExecutor;
};
struct HookInput {
    HookKind kind;
    std::string sessionId;
    std::string runId;
    ToolCall call;
    ToolResult result;
    std::string text;
    ii::json::Object context; // Lifecycle identity, plus stop_hook_active on stop callbacks.
    std::shared_ptr<const ModelHookContext> modelContext; // Host-only model/history, never serialized into command/HTTP input.
};
struct HookResult {
    bool block = false;
    std::string feedback;
    std::optional<ii::json::Object> updatedArguments;
    std::optional<PermissionDecision> permission; // Invocation-only; existing deny/ask rules and scope still apply.
    bool stop = false; // Stop the current run, distinct from requesting another Stop-hook turn.
    std::string stopReason;
    ii::json::Array diagnostics;
    std::optional<std::string> initialUserMessage; // SessionStart schedules this through the normal prompt input queue.
    std::optional<PermissionResponse> permissionResponse; // PermissionRequest only; decision and payload stay together.
    std::optional<ii::json::Item> updatedMCPToolOutput; // Successful imported MCP PostToolUse: string or validated MCP content array.
};
using Hook = std::function<HookResult(const HookInput&, const CancellationToken&)>;
using PermissionCallback = std::function<bool(const ToolCall&, const PermissionDecision&, const ToolContext&)>;
using PermissionResponseCallback = std::function<PermissionResponse(const ToolCall&,const PermissionDecision&,const ToolContext&)>;
using PermissionUpdateCallback = std::function<void(const ii::json::Array&,const ToolContext&)>;
struct ToolRunnerOptions {
    std::vector<Hook> hooks;
    PermissionCallback permission;
    int maxResultCharacters = 24000;
    PermissionResponseCallback permissionResponse; // Used after request hooks, before the legacy bool callback.
    PermissionUpdateCallback permissionUpdates; // Trusted host operation; must apply all updates or throw.
    std::shared_ptr<PermissionRequests> permissionRequests; // Optional remote channel, racing local request handlers.
    std::shared_ptr<Model> hookModel;
    std::string hookModelName; // Fallback when a standalone ToolContext has no session snapshot.
    AgentHookExecutor hookAgent;
    std::shared_ptr<class PlanMode> planning;
};
class IIMULTIMODALAGENT_EXPORT ToolRunner {
public:
    ToolRunner(std::shared_ptr<ToolRegistry>, std::shared_ptr<const PermissionPolicy>, ToolRunnerOptions = {});
    ToolResult run(ToolCall call, const ToolContext&, const EventCallback& = {}) const;
    bool concurrencySafe(const ToolCall&) const;
private:
    std::shared_ptr<ToolRegistry> registry_;
    std::shared_ptr<const PermissionPolicy> policy_;
    ToolRunnerOptions options_;
};
// Read, Write, Edit, Glob, Grep and Bash. File paths are restricted to the original
// workspace and the current policy's trusted working-directory snapshot.
// Bash is a permission-controlled process, not an OS sandbox.
IIMULTIMODALAGENT_EXPORT void registerWorkspaceTools(ToolRegistry&, const std::string& workspaceRoot);
class ShellTasks;
// Opt in to host-owned background Bash, TaskOutput, TaskStop and ShellTaskList.
IIMULTIMODALAGENT_EXPORT void registerWorkspaceTools(ToolRegistry&, const std::string& workspaceRoot, std::shared_ptr<ShellTasks>);
// Host-private files/directories remain inaccessible from workspace file/search tools,
// including through additional roots. Only this session's own artifacts/shell output can be read.
IIMULTIMODALAGENT_EXPORT void registerWorkspaceTools(ToolRegistry&, const std::string& workspaceRoot,
    std::shared_ptr<ShellTasks>, const std::vector<std::string>& privatePaths);
}
