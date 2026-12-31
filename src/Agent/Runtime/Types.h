#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

#include <iiMultimodalAgent/Inference.h>
#include <optional>

namespace iiMultimodalAgent::agent {
struct Session;
class PermissionRequests;
enum class PermissionMode { Default, AcceptEdits, DontAsk, Bypass, Plan };

enum class MessageRole { User, Assistant, Tool };
enum class RunStatus { Completed, Cancelled, TurnLimit, Failed, Deferred };
enum class EventKind { Started, ModelDelta, Message, ToolStarted, ToolProgress, ToolFinished,
    PermissionRequested, Hook, Finished, InstructionsLoaded, CompactionStarted, CompactionProgress, Compacted,
    InputDelivered, Interrupted, PermissionResolved, MemoryRecall, MemoryExtraction, MemoryDream, Procedure };
struct ToolCall {
    std::string id;
    std::string name;
    ii::json::Object arguments;
    bool operator==(const ToolCall&) const = default;
};
struct Message {
    std::string id;
    MessageRole role = MessageRole::User;
    std::string text;
    std::vector<ToolCall> toolCalls;
    std::string toolCallId;
    bool isError = false;
    ii::json::Object data;
    ii::json::Array content;
    ii::json::Object metadata;
    bool operator==(const Message&) const = default;
};
struct ToolDefinition {
    std::string name;
    std::string description;
    ii::json::Object inputSchema;
    ii::json::Object outputSchema;
    bool readOnly = false;
    bool concurrencySafe = false;
    bool editsFiles = false;
    bool deferred = false;
    ii::json::Object metadata;
};
struct ToolResult {
    std::string text;
    ii::json::Object data;
    bool isError = false;
    ii::json::Array content;
    ii::json::Object metadata;
};
struct ToolContext {
    std::string sessionId;
    std::string runId;
    std::string workingDirectory;
    std::string artifactsDirectory;
    CancellationToken cancellation;
    std::function<void(const ii::json::Object&)> progress;
    std::uint64_t contextRevision = 0; // Read-before-edit observations expire after compaction.
    std::shared_ptr<const Session> sessionSnapshot; // Immutable parent context at the tool batch boundary.
    std::vector<std::string> allowedTools; // Trusted invocation grants, never restored from transcript metadata.
    std::vector<std::string> workingDirectories; // Host policy snapshot, replaced by ToolRunner before preparation; never accepted from wire input.
    std::string transcriptPath; // Host-owned transcript location for hooks; empty for standalone tool calls.
    std::shared_ptr<PermissionRequests> permissionRequests; // Trusted channel override; never accepted from wire input.
    std::optional<PermissionMode> permissionMode; // Trusted invocation override, used by isolated verification agents.
    bool verificationAgent = false; // Host-only scope for the verifier's reserved result tool.
    std::shared_ptr<class AsyncHookScope> asyncHooks; // Host lifetime/delivery; never a model or wire field.
    std::optional<CancellationToken> hookCancellation; // Hard run cancellation; foreground input interrupts stay separate.
    bool forceSynchronousHooks = false;
    std::string planFilePath, plansDirectory; // Host-owned paths; only this exact plan file is accessible.
    bool planModeActive = false;
    int maxPlanBytes = 65536;
    std::string planningSessionId; // MCP owner binding; never accepted from model or wire input.
    ii::json::Object approvedToolPreview; // Original prepared metadata, populated only after a trusted Allow response.
    std::string planningState; // Admission snapshot used by the planning execution barrier.
    std::vector<std::string> protectedPaths; // Host-only file/search exclusions; never accepted from model or wire metadata.
    int maxReadBytes = 1024 * 1024; // Host excerpt budget; partial reads never authorize an edit.
    std::string expectedReadSha256; // Optional host snapshot check, applied before recording a read.
    bool readOnlyShell = false; // Host-only native classifier + fixed environment; never accepted from model/wire input.
    // Trusted Engine binding, never decoded from arguments, transcripts or MCP.
    std::string originalWorkingDirectory;
    std::uint64_t workspaceRevision = 0;
    std::string fileCheckpointId; // Accepted user-message ID; empty direct edits get a fresh checkpoint.
    std::function<void(const std::string&,const std::optional<std::string>&,const ToolContext&)> beforeFileWrite;
    std::shared_ptr<class Procedures> procedures; // Trusted host return channel; never decoded from wire/model input.
    std::string procedureOwnerSessionId, procedureId, procedureToolCallId, procedureAgentId;
    int procedureTurn = 0;
    std::shared_ptr<const class DecisionGate> decisionGate;
    std::shared_ptr<const struct DecisionReceipt> decisionReceipt; // Exact host-evaluated call, not model authority.
};
struct ModelRequest {
    std::string model;
    std::string systemPrompt;
    std::vector<Message> messages;
    std::vector<ToolDefinition> tools;
    GenerationOptions generation;
    std::string contextId;
    bool summarizing = false; // Tools are disabled; the supplied system prompt defines the summary task.
    ii::json::Object responseSchema;
    std::optional<bool> enableThinking;
    bool systemPromptOnly = false; // Use exactly the host's task instruction without the normal agent preamble.
    std::string toolChoice = "auto";
    bool verificationAgent = false; // Host provenance; never accepted from wire/model data.
    bool parallelToolCalls = true; // Native generation hint; Engine also validates its actual call-count limit.
};
struct ModelReply {
    std::string text;
    std::vector<ToolCall> toolCalls;
    Usage usage;
};
class IIMULTIMODALAGENT_EXPORT Model {
public:
    virtual ~Model() = default;
    // May be invoked concurrently by distinct runs. Must cooperate with cancellation.
    virtual ModelReply generate(const ModelRequest&, const CancellationToken&,
        const std::function<bool(const std::string&)>& onDelta) = 0;
    // Return native template/tokenizer counts, or nullopt if this adapter cannot measure.
    virtual std::optional<ContextBudget> measure(const ModelRequest&, const CancellationToken&) { return std::nullopt; }
};
struct Compaction {
    std::string id;
    std::string previousId;
    std::string atMessageId; // Raw transcript tail when the checkpoint was committed.
    std::string throughMessageId; // Covered raw prefix; empty for a micro-only checkpoint.
    std::string summary;
    std::string retainedUserMessageId; // Exact latest input, when covered by the summary.
    std::vector<std::string> clearedToolMessageIds; // Cumulative replacements in the retained suffix.
    std::int64_t inputTokensBefore = 0;
    std::int64_t inputTokensAfter = 0;
};
struct Session {
    std::string id;
    std::string model;
    std::string systemPrompt;
    std::string workingDirectory;
    std::vector<Message> messages;
    std::vector<Compaction> compactions;
    std::string parentSessionId; // Optional lineage; not an authorization grant.
};
struct RunRequest {
    std::string sessionId;
    std::string prompt;
    GenerationOptions generation;
    int maxTurns = 32;
    std::vector<std::string> contextPaths; // Explicit workspace paths whose instructions apply before the first model call.
    std::string skill; // Optional direct user invocation; prompt may be empty when set.
    std::string skillArguments;
    ii::json::Object promptMetadata; // Trusted C++ host provenance, never accepted from API/IPC/MCP input.
    std::vector<std::string> allowedTools; // Trusted host/child invocation grants; expires at the end of this run.
    bool userPrompt = true; // C++ host provenance. Internal delegated instructions are not user submissions.
    std::shared_ptr<PermissionRequests> permissionRequests; // Trusted per-run channel; not transcript/model authority.
    ii::json::Array content; // Native text/image/audio/video blocks; preserved in the transcript.
};
struct RunUsage {
    std::int64_t promptTokens = 0;
    std::int64_t generatedTokens = 0;
    std::int64_t cachedTokens = 0;
    std::int64_t droppedMessages = 0;
    std::int64_t summaryPromptTokens = 0;
    std::int64_t summaryGeneratedTokens = 0;
    int compactions = 0;
    std::int64_t memoryRecallPromptTokens = 0;
    std::int64_t memoryRecallGeneratedTokens = 0;
    std::int64_t memoryRecallCachedTokens = 0;
};
struct CompactRequest {
    std::string sessionId;
    GenerationOptions generation;
    std::string instructions;
};
struct RunResult {
    std::string runId;
    std::string sessionId;
    std::string text;
    RunStatus status = RunStatus::Failed;
    int turns = 0;
    RunUsage usage;
    ErrorCode errorCode = ErrorCode::None;
    std::string errorMessage;
    ii::json::Object decision; // Last probability/value assessment; Deferred is a deliberate no-op.
    std::string selectedModel;
    ii::json::Object routing; // Last per-turn model-route assessment, separate from tool economics.
};
struct Event {
    EventKind kind = EventKind::Started;
    std::string runId;
    std::string sessionId;
    std::string toolCallId;
    std::string text;
    ii::json::Object data;
};
using EventCallback = std::function<void(const Event&)>;
struct RunHandle {
    std::string runId;
    CancellationToken cancellation;
    std::shared_future<RunResult> result;
    void cancel() const noexcept { cancellation.cancel(); }
};
IIMULTIMODALAGENT_EXPORT std::string enumName(MessageRole);
IIMULTIMODALAGENT_EXPORT std::string enumName(RunStatus);
IIMULTIMODALAGENT_EXPORT std::string enumName(EventKind);
IIMULTIMODALAGENT_EXPORT ii::json::Object toJson(const ToolCall&);
IIMULTIMODALAGENT_EXPORT ii::json::Object toJson(const ToolDefinition&);
IIMULTIMODALAGENT_EXPORT ii::json::Object toJson(const Message&);
IIMULTIMODALAGENT_EXPORT ii::json::Object toJson(const RunResult&);
IIMULTIMODALAGENT_EXPORT ii::json::Object toJson(const Event&);
IIMULTIMODALAGENT_EXPORT ii::json::Object toJson(const Compaction&);
IIMULTIMODALAGENT_EXPORT Compaction compactionFromJson(const ii::json::Object&);
// Reconstructs only the model-visible view. Session.messages always contains the original records.
IIMULTIMODALAGENT_EXPORT std::vector<Message> modelMessages(const Session&);
IIMULTIMODALAGENT_EXPORT Message messageFromJson(const ii::json::Object&);
IIMULTIMODALAGENT_EXPORT ModelReply replyFromJson(const ii::json::Object&);
// Rejects duplicate IDs and unmatched/interleaved results. Pending calls are allowed only at the tail.
IIMULTIMODALAGENT_EXPORT std::vector<ToolCall> pendingToolCalls(const std::vector<Message>&);
}
