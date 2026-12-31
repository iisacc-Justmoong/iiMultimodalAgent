#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include <set>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Types.h>
#include <iiMultimodalAgent/agent/ProtocolState.h>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool value, const std::string& message) { if (!value) throw Error(ErrorCode::ProtocolError, message); }
std::string id() { return iiLocalLLM::detail::requestId(); }
ToolCall callFromJson(const ii::json::Object& o) {
    for (auto it = o.begin(); it != o.end(); ++it)
        require(it->first == "id" || it->first == "name" || it->first == "arguments", "Unknown tool call field: " + it->first);
    static const agent_text::Pattern name("^[A-Za-z0-9_.:-]{1,128}$");
    require(o["name"].is_text() && name.search(o["name"].text()).matched(), "Invalid tool name");
    require(o["arguments"].is_object(), "Tool arguments must be an object");
    require(!o.contains("id") || (o["id"].is_text() && !o["id"].text().empty() && o["id"].text().size() <= 128), "Invalid tool call ID");
    return {o.contains("id") ? o["id"].text() : id(), o["name"].text(), o["arguments"].object()};
}
}
std::string enumName(MessageRole v) {
    switch(v) { case MessageRole::User: return "user"; case MessageRole::Assistant: return "assistant"; case MessageRole::Tool: return "tool"; }
    return "unknown";
}
std::string enumName(RunStatus v) {
    switch(v) { case RunStatus::Completed: return "completed"; case RunStatus::Cancelled: return "cancelled";
        case RunStatus::TurnLimit: return "turn_limit"; case RunStatus::Failed: return "failed"; case RunStatus::Deferred: return "deferred"; }
    return "unknown";
}
std::string enumName(EventKind v) {
    switch(v) { case EventKind::Procedure: return "procedure"; case EventKind::Started: return "started"; case EventKind::ModelDelta: return "model_delta";
        case EventKind::Message: return "message"; case EventKind::ToolStarted: return "tool_started";
        case EventKind::ToolProgress: return "tool_progress"; case EventKind::ToolFinished: return "tool_finished";
        case EventKind::PermissionRequested: return "permission_requested"; case EventKind::Hook: return "hook";
        case EventKind::Finished: return "finished"; case EventKind::InstructionsLoaded: return "instructions_loaded";
        case EventKind::CompactionStarted: return "compaction_started"; case EventKind::CompactionProgress: return "compaction_progress";
        case EventKind::Compacted: return "compacted"; case EventKind::InputDelivered: return "input_delivered";
        case EventKind::Interrupted: return "interrupted"; case EventKind::PermissionResolved: return "permission_resolved";
        case EventKind::MemoryRecall: return "memory_recall";
        case EventKind::MemoryExtraction: return "memory_extraction";
        case EventKind::MemoryDream: return "memory_dream"; }
    return "unknown";
}
ii::json::Object toJson(const ToolCall& c) { return {{"id", c.id}, {"name", c.name}, {"arguments", c.arguments}}; }
ii::json::Object toJson(const ToolDefinition& t) {
    ii::json::Object o{{"name", t.name}, {"description", t.description}, {"inputSchema", t.inputSchema},
        {"annotations", ii::json::Object{{"readOnlyHint", t.readOnly}, {"concurrencySafe", t.concurrencySafe}}}};
    if (!t.outputSchema.empty()) o.set("outputSchema", t.outputSchema);
    if (!t.metadata.empty()) o.set("_meta", t.metadata);
    return o;
}
ii::json::Object toJson(const Message& m) {
    ii::json::Array calls; for (const auto& c : m.toolCalls) calls.push_back(toJson(c));
    ii::json::Object value{{"id", m.id}, {"role", enumName(m.role)}, {"text", m.text}, {"tool_calls", calls},
        {"tool_call_id", m.toolCallId}, {"is_error", m.isError}, {"data", m.data}};
    if (!m.content.empty()) value["content"] = m.content;
    if (!m.metadata.empty()) value["metadata"] = m.metadata;
    return value;
}
ii::json::Object toJson(const RunResult& r) {
    return {{"run_id", r.runId}, {"session_id", r.sessionId}, {"text", r.text}, {"status", enumName(r.status)},
        {"turns", r.turns}, {"usage", ii::json::Object{{"prompt_tokens", r.usage.promptTokens}, {"generated_tokens", r.usage.generatedTokens},
            {"cached_tokens", r.usage.cachedTokens}, {"dropped_messages", r.usage.droppedMessages}, {"summary_prompt_tokens", r.usage.summaryPromptTokens},
            {"summary_generated_tokens", r.usage.summaryGeneratedTokens}, {"compactions", r.usage.compactions},
            {"memory_recall_prompt_tokens",r.usage.memoryRecallPromptTokens},{"memory_recall_generated_tokens",r.usage.memoryRecallGeneratedTokens},
            {"memory_recall_cached_tokens",r.usage.memoryRecallCachedTokens}}},
        {"error_code", iiLocalLLM::enumName(r.errorCode)}, {"error_message", r.errorMessage},{"decision",r.decision},
        {"selected_model", r.selectedModel}, {"routing", r.routing}};
}
ii::json::Object toJson(const Event& e) {
    return {{"event", enumName(e.kind)}, {"run_id", e.runId}, {"session_id", e.sessionId},
        {"tool_call_id", e.toolCallId}, {"text", e.text}, {"data", e.data}};
}
ModelReply replyFromJson(const ii::json::Object& o) {
    for (auto it = o.begin(); it != o.end(); ++it) require(it->first == "text" || it->first == "tool_calls", "Unknown model reply field: " + it->first);
    require(!o.contains("text") || o["text"].is_text(), "Reply text must be a string");
    require(!o.contains("tool_calls") || o["tool_calls"].is_array(), "tool_calls must be an array");
    ModelReply r; r.text = o["text"].text();
    std::set<std::string> ids;
    require(o["tool_calls"].array().size() <= 64, "Too many tool calls");
    for (const auto& v : o["tool_calls"].array()) {
        require(v.is_object(), "Tool call must be an object");
        auto call = callFromJson(v.object());
        require(!ids.contains(call.id), "Duplicate tool call ID"); ids.insert(call.id);
        r.toolCalls.push_back(std::move(call));
    }
    require(!ii::core::trim_ascii(r.text).empty() || !r.toolCalls.empty(), "Empty model reply");
    return r;
}
Message messageFromJson(const ii::json::Object& o) {
    require(o["id"].is_text() && !o["id"].text().empty(), "Missing message ID");
    require(o["text"].is_text() && o["tool_calls"].is_array() && o["tool_call_id"].is_text()
        && o["is_error"].is_boolean() && o["data"].is_object(), "Invalid transcript message fields");
    require((!o.contains("content") || o["content"].is_array()) && (!o.contains("metadata") || o["metadata"].is_object()),
        "Invalid transcript content or metadata");
    const auto role = o["role"].text();
    require(role == "user" || role == "assistant" || role == "tool", "Invalid transcript role");
    Message m{o["id"].text(), role == "user" ? MessageRole::User : role == "assistant" ? MessageRole::Assistant : MessageRole::Tool,
        o["text"].text(), {}, o["tool_call_id"].text(), o["is_error"].flag(), o["data"].object(),
        o["content"].array(), o["metadata"].object()};
    for (const auto& v : o["tool_calls"].array()) {
        require(v.is_object() && v.object().contains("id"), "Invalid transcript tool call");
        m.toolCalls.push_back(callFromJson(v.object()));
    }
    return m;
}
std::vector<ToolCall> pendingToolCalls(const std::vector<Message>& messages) {
    detail::ProtocolState state;
    for (const auto& message : messages) state.accept(message);
    return state.pending;
}
}
