#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

#include <iiMultimodalAgent/agent/Skills.h>
#include <iiMultimodalAgent/agent/Tools.h>
#include <iiMultimodalAgent/agent/SessionStore.h>
#include <iiMultimodalAgent/agent/ProjectContext.h>
#include <iiMultimodalAgent/agent/Compaction.h>
#include <iiMultimodalAgent/agent/ToolSearch.h>
#include <iiMultimodalAgent/agent/TaskStore.h>
#include <iiMultimodalAgent/agent/InputQueue.h>
#include <iiMultimodalAgent/agent/AsyncHooks.h>
#include <iiMultimodalAgent/agent/PlanMode.h>
#include <iiMultimodalAgent/agent/UserQuestions.h>
#include <iiMultimodalAgent/agent/ProjectMemory.h>
#include <iiMultimodalAgent/agent/MemoryRecall.h>
#include <iiMultimodalAgent/agent/MemoryExtraction.h>
#include <iiMultimodalAgent/agent/SessionHistory.h>
#include <iiMultimodalAgent/agent/MemoryDream.h>
#include <iiMultimodalAgent/agent/WebFetch.h>
#include <iiMultimodalAgent/agent/Lsp.h>
#include <iiMultimodalAgent/agent/Worktrees.h>
#include <iiMultimodalAgent/agent/FileCheckpoints.h>
#include <iiMultimodalAgent/agent/Procedures.h>
#include <iiMultimodalAgent/agent/DecisionGate.h>
#include <iiMultimodalAgent/agent/MultimodalTools.h>
#include <iiMultimodalAgent/Inference.h>

namespace ii::harness { class RuntimeMount; }
namespace iiMultimodalAgent::agent {
using RuntimeMount = ii::harness::RuntimeMount;
struct PluginSnapshot;
struct EngineOptions {
    std::string sessionsDirectory;
    int maxConcurrentRuns = 4;
    int maxQueuedRuns = 32;
    int maxConcurrentTools = 10;
    int maxToolCallsPerTurn = 64;
    int maxInputCharacters = 1024 * 1024;
    std::vector<Hook> hooks;
    PermissionCallback permission;
    ProjectContextOptions projectContext;
    CompactionOptions compaction;
    ToolSearchOptions toolSearch;
    bool taskToolsEnabled = false; // Opt in for embedded hosts; daemon/MCP CLI enable it by default.
    bool taskToolsDeferred = true;
    std::shared_ptr<TaskStore> taskStore; // Optional host-owned store, e.g. team boards.
    std::function<std::string(const std::string&)> taskListId; // Trusted session -> board namespace.
    InputQueueOptions inputQueue;
    int maxQueuedInputsPerRun = 0; // 0 uses normal batches; coordinators may reserve one assignment per run.
    SkillOptions skills;
    std::shared_ptr<const PluginSnapshot> pluginSnapshot; // Frozen data, assigned by the host composition layer.
    std::vector<Tool> additionalTools; // Host-owned orchestration tools; merged into each live registry snapshot.
    std::function<bool(const ToolDefinition&)> toolFilter; // Applied before and after deferred discovery.
    // Invoked outside engine locks, before each model turn and native dispatch.
    // May add live host definitions; duplicates with any other source are errors.
    std::function<std::vector<Tool>()> additionalToolsProvider;
    SkillForkExecutor forkedSkill; // Synchronous child execution, supplied by Subagents::attach().
    bool sessionStartHooks = true; // Main SessionStart/End; delegated engines use SubagentStart/Stop instead.
    int sessionEndTimeoutMs = 1500; // Shared cooperative budget for this session's end hooks.
    PermissionResponseCallback permissionResponse;
    PermissionUpdateCallback permissionUpdates;
    std::shared_ptr<PermissionRequests> permissionRequests;
    int maxAsyncHookRecords = 128;
    int maxAsyncHookWakeRuns = 8; // Per explicit run; 0 disables automatic wake, retaining queued context.
    bool planToolsEnabled = false; // Embedded hosts opt in; daemon and agent-enabled MCP default to enabled.
    bool planToolsDeferred = true;
    bool userQuestionsEnabled = false; // Embedded hosts opt in; daemon/agent MCP enable by default.
    UserQuestionOptions userQuestions;
    bool projectMemoryEnabled = false; // Embedded hosts opt in; daemon and agent MCP enable by default.
    ProjectMemoryOptions projectMemory; // Empty directory uses sessionsDirectory/memory.
    MemoryRecallOptions memoryRecall; // Automatic prefetch and explicit host recall; no external provider is introduced.
    MemoryExtractionOptions memoryExtraction; // Isolated automatic maintenance after a main-agent response.
    bool sessionHistoryEnabled = false; // Embedded opt-in; daemon and agent MCP enable it by default.
    SessionHistoryOptions sessionHistory; // Uses this Engine's sessionsDirectory; no external path from a caller.
    bool webFetchEnabled = false; // Embedded opt-in; agent-enabled daemon/MCP expose it by default.
    WebFetchOptions webFetch;
    WorktreeOptions worktrees; // Embedded hosts opt in; daemon/agent MCP enable by default.
    LspOptions lsp; // Explicit trusted server configuration; empty disables LSP.
    MemoryDreamOptions memoryDream; // Available with memory + history; automatic scheduling is opt-in.
    bool fileCheckpointsEnabled = false; // Embedded opt-in; daemon and agent MCP enable by default.
    std::shared_ptr<Procedures> procedures; // Empty creates an observation-only channel.
    std::string procedureOwnerSessionId, parentProcedureId, procedureAgentId; // Host child lineage, never caller parameters.
    DecisionOptions decision; // Trusted host economics; enabled by default, missing input defers.
    MultimodalServices multimodal; // Host-owned image/audio/speech backends and output budget.
};
class IIMULTIMODALAGENT_EXPORT Engine {
public:
    Engine(std::shared_ptr<Model>, std::shared_ptr<ToolRegistry>,
        std::shared_ptr<const PermissionPolicy>, EngineOptions);
    // Calls close(). Do not destroy, close or end a session from its hook/event callback.
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    Session createSession(std::string model, std::string workspace, std::string systemPrompt = {});
    Session session(const std::string& id) const;
    Session sessionMetadata(const std::string& id) const;
    std::string transcriptPath(const std::string& sessionId) const;
    std::shared_ptr<Model> hookModel() const; // C++ host binding for direct MCP/ToolRunner hooks; not a wire capability.
    AgentHookExecutor hookAgent() const; // Owns its captured host configuration; does not re-enter this Engine's session lock.
    std::shared_ptr<AsyncHookScope> hookScope(const std::string& sessionId) const; // Host binding for direct MCP hooks.
    ii::json::Object hookStatus(const std::string& sessionId, int offset = 0, int limit = 32) const;
    // With no hookId, also suppress queued wakes and cancel an active automatic
    // wake run. A subsequent explicit run re-enables wakes with a fresh budget.
    ii::json::Object cancelHooks(const std::string& sessionId, const std::string& hookId = {}) const;
    SkillCatalog skills(const std::string& sessionId, const CancellationToken& = {}) const;
    ii::json::Object plugins() const;
    ii::json::Object permissions(const std::string& sessionId, const CancellationToken& = {}) const;
    ii::json::Object procedures(const std::string& sessionId,std::int64_t after=0,int limit=128) const;
    ii::json::Object respondProcedure(const std::string& procedureId,const ii::json::Object& response,const std::string& ownerSessionId = {}) const;
    bool projectMemoryEnabled() const;
    ii::json::Object memory(const std::string& sessionId,const std::string& query = {},const CancellationToken& = {}) const;
    bool memoryRecallEnabled() const;
    // Explicit recall returns notes without appending them to the conversation.
    ii::json::Object recallMemory(const std::string& sessionId,const std::string& query,const CancellationToken& = {}) const;
    bool memoryExtractionEnabled() const;
    ii::json::Object extractMemory(const std::string& sessionId,const CancellationToken& = {}) const;
    ii::json::Object memoryExtractionStatus(const std::string& sessionId,int offset = 0,int limit = 32) const;
    ii::json::Object cancelMemoryExtraction(const std::string& sessionId) const;
    bool drainMemoryExtractions(int timeoutMs,const std::string& sessionId = {},const CancellationToken& = {}) const;
    bool memoryDreamAvailable() const;
    bool automaticMemoryDream() const;
    ii::json::Object consolidateMemory(const std::string& sessionId,const CancellationToken& = {}) const;
    ii::json::Object memoryDreamStatus(const std::string& sessionId,int offset=0,int limit=8) const;
    ii::json::Object cancelMemoryDream(const std::string& sessionId) const;
    bool drainMemoryDreams(int timeoutMs,const std::string& sessionId={},const CancellationToken& = {}) const;
    // Host registry composition; preserves the original workspace tool schemas.
    void bindProjectMemoryTools(ToolRegistry&,bool deferredForget = true) const;
    ToolResult runMemoryTool(const std::string& sessionId,const std::string& name,const ii::json::Object& arguments = {},
        const CancellationToken& = {},const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    std::optional<Tool> webFetchTool(bool deferred = false) const;
    ToolResult runWebFetch(const std::string& sessionId,const ii::json::Object&,const CancellationToken& = {},
        const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    bool graphQLAvailable() const;
    ToolResult runGraphQL(const std::string& sessionId,const ii::json::Object&,const CancellationToken& = {},
        const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    std::optional<Tool> lspTool(bool deferred=false) const;
    ToolResult runLsp(const std::string& sessionId,const ii::json::Object&,const CancellationToken& = {},
        const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    ii::json::Object lspStatus(const std::string& sessionId,const CancellationToken& = {}) const;
    bool notebookToolsEnabled() const;
    bool fileCheckpointsEnabled() const;
    ii::json::Object fileCheckpoints(const std::string& sessionId,const CancellationToken& = {}) const;
    ii::json::Object checkpointFiles(const std::string& sessionId,const CancellationToken& = {}) const;
    ToolResult rewindFiles(const std::string& sessionId,const std::string& messageId,bool dryRun=false,
        const CancellationToken& = {},const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    // Read accepts notebook_path plus optional offset/limit; NotebookEdit uses
    // its native arguments. A session lease binds observations to compaction.
    ToolResult runNotebookTool(const std::string& sessionId,const std::string& name,const ii::json::Object&,
        const CancellationToken& = {},const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    bool worktreesEnabled() const;
    std::optional<Tool> worktreeTool(const std::string& name,bool deferred=false) const;
    ii::json::Object worktreeStatus(const std::string& sessionId,const CancellationToken& = {}) const;
    ToolResult runWorktreeTool(const std::string& sessionId,const std::string& name,const ii::json::Object&,
        const CancellationToken& = {},const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    // Trusted direct-tool/MCP scope. With worktrees enabled or leaseSession set,
    // retains admission and a transcript lease. Rejects a busy run and binds the
    // context revision so file observations expire after compaction.
    std::shared_ptr<void> bindWorkspaceContext(ToolContext&) const;
    std::shared_ptr<void> bindWorkspaceContext(ToolContext&,bool leaseSession) const;
    void bindDecisionContext(ToolContext&,const std::string& ownerSessionId = {}) const;
    std::vector<std::string> sessions() const;
    std::optional<Tool> sessionSearchTool(bool deferred = false) const;
    ToolResult runSessionSearch(const std::string& ownerSessionId,const ii::json::Object& arguments,
        const CancellationToken& = {},const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    Session forkSession(const std::string& id, const std::string& throughMessageId = {});
    // Cancel/join this session's accepted work, stop its native background jobs,
    // then run non-vetoing SessionEnd hooks. Retains history; a later run resumes.
    // Cancellation is checked before admission; admitted cleanup owns its token.
    ii::json::Object endSession(const std::string& id, std::string reason = "other", const CancellationToken& = {});
    // Ends this activation with reason clear, preserves background jobs, creates
    // an empty session and runs SessionStart(clear) immediately. Old history and
    // pending user input remain addressable under the previous ID. Check complete
    // and diagnostics: independent owners/files are not one atomic transaction.
    ii::json::Object clearSession(const std::string& id,const CancellationToken& = {});
    // Stops admission and closes all sessions touched by this Engine. Idempotent.
    ii::json::Array close(std::string reason = "other");
    ProjectContext context(const std::string& sessionId, const std::vector<std::string>& targetPaths = {}, const CancellationToken& = {}) const;
    RunHandle run(RunRequest, EventCallback = {});
    // Inject a host-selected Core mount for this foreground request only. The mount cannot be
    // inherited by later requests, model output, hooks, child sessions or network clients.
    RunHandle runMounted(RunRequest, std::shared_ptr<RuntimeMount>, EventCallback = {});
    RunHandle compact(CompactRequest, EventCallback = {});
    ii::json::Object enqueueInput(const std::string& sessionId, const ii::json::Object&, const CancellationToken& = {});
    ii::json::Object queuedInputs(const std::string& sessionId, int offset = 0, int limit = 100, const CancellationToken& = {}) const;
    ii::json::Object removeInput(const std::string& sessionId, const std::string& inputId, const CancellationToken& = {}) const;
    // Start an idle session from queued input. prompt must be empty; generation,
    // maxTurns and contextPaths use the same contract as run().
    RunHandle runQueued(RunRequest, EventCallback = {});
    bool taskToolsEnabled() const;
    bool backgroundTasksEnabled() const;
    bool subagentsEnabled() const;
    bool teamsEnabled() const;
    std::vector<ToolDefinition> teamToolDefinitions() const;
    ToolResult runTeamTool(const std::string& sessionId,const std::string& name,const ii::json::Object& arguments = {},
        const CancellationToken& = {},const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    std::vector<ToolDefinition> subagentToolDefinitions() const;
    bool permissionRequestsEnabled() const;
    std::optional<Tool> userQuestionTool(bool deferred = false) const;
    ToolResult runQuestionTool(const std::string& sessionId,const ii::json::Object& arguments,
        const CancellationToken& = {},const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    std::shared_ptr<PlanMode> planning() const; // Trusted host/MCP binding; null when disabled.
    ii::json::Object planStatus(const std::string& sessionId,const CancellationToken& = {}) const;
    ToolResult runPlanTool(const std::string& sessionId,const std::string& name,const ii::json::Object& arguments = {},
        const CancellationToken& = {},const EventCallback& = {},std::shared_ptr<PermissionRequests> = {}) const;
    void stopSubagents(const std::string& sessionId) const; // Host lifecycle cleanup for subagents and teammates, independent of model permissions.
    ToolResult runSubagentTool(const std::string& sessionId, const std::string& name, const ii::json::Object& arguments = {},
        const CancellationToken& = {}, const EventCallback& = {}, std::shared_ptr<PermissionRequests> = {}) const;
    ToolResult runShellTool(const std::string& sessionId, const std::string& name, const ii::json::Object& arguments = {},
        const CancellationToken& = {}, const EventCallback& = {}, std::shared_ptr<PermissionRequests> = {}) const;
    // Uses the same policy and hooks as model calls. Available during an active
    // run; the task transaction uses a separate lock from the transcript lease.
    ToolResult runTaskTool(const std::string& sessionId, const std::string& name, const ii::json::Object& arguments = {},
        const CancellationToken& = {}, const EventCallback& = {}, std::shared_ptr<PermissionRequests> = {}) const;
private:
    ii::json::Object endSessionImpl(const std::string&,std::string,const CancellationToken&,bool clear);
    RunHandle submit(RunRequest, EventCallback, bool compactOnly, std::string instructions = {}, bool queuedOnly = false);
    class Impl;
    std::shared_ptr<Impl> d;
};
// Native structured conversation adapter. Unsupported runtimes fail explicitly.
// Uses the existing Service scheduler, model residency policy, and bounded KV cache.
class IIMULTIMODALAGENT_EXPORT ServiceModel final : public Model {
public:
    explicit ServiceModel(Service& service);
    ModelReply generate(const ModelRequest&, const CancellationToken&, const TextCallback&) override;
    std::optional<ContextBudget> measure(const ModelRequest&, const CancellationToken&) override;
private:
    Service& service_;
};
}
