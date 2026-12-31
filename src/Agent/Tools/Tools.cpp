#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <memory>
#include <AgentFiles.h>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Tools.h>
#include <iiMultimodalAgent/agent/Procedures.h>
#include <iiMultimodalAgent/agent/DecisionProtocol.h>
#include <iiMultimodalAgent/agent/PlanMode.h>
#include <iiMultimodalAgent/agent/McpResult.h>
#include <iiMultimodalAgent/agent/PermissionResponses.h>
#include <iiMultimodalAgent/agent/PermissionRequests.h>
#include <iiMultimodalAgent/agent/PermissionRulesInternal.h>
#include <jsoncons/json.hpp>
#include <jsoncons_ext/jsonschema/jsonschema.hpp>
#include <map>
#include <shared_mutex>
#include <mutex>
#include <future>

namespace iiMultimodalAgent::agent {
namespace {
using Schema = jsoncons::jsonschema::json_schema<jsoncons::json>;
jsoncons::json convert(const ii::json::Object& o) {
    return jsoncons::json::parse(ii::json::serialize(o));
}
std::shared_ptr<Schema> compile(ii::json::Object o) {
    if (!o.contains("$schema")) o.set("$schema", "https://json-schema.org/draft/2020-12/schema");
    try { return std::make_shared<Schema>(jsoncons::jsonschema::make_json_schema(convert(o))); }
    catch (const std::exception& e) { throw Error(ErrorCode::InvalidArgument, "Invalid tool schema: " + std::string(e.what())); }
}
void event(const EventCallback& cb, EventKind kind, const ToolContext& c, const ToolCall& call, std::string text = {}, ii::json::Object data = {}) {
    if (!cb) return;
    try { cb({kind, c.runId, c.sessionId, call.id, std::move(text), std::move(data)}); }
    catch (...) { throw Error(ErrorCode::ConsumerFailure, "Agent event consumer threw an exception"); }
}
}
struct ToolRegistry::Entry {
    Tool tool;
    std::shared_ptr<Schema> input, output;
    void validateInput(const ii::json::Object& value) const {
        if (!input->is_valid(convert(value))) throw Error(ErrorCode::InvalidArgument, "Tool arguments do not satisfy inputSchema: " + tool.definition.name);
    }
    void validateOutput(const ii::json::Object& value) const {
        if (output && !output->is_valid(convert(value))) throw Error(ErrorCode::ProtocolError, "Tool result does not satisfy outputSchema: " + tool.definition.name);
    }
};
class ToolRegistry::Impl {
public:
    mutable std::shared_mutex mutex;
    std::map<std::string, std::shared_ptr<const Entry>> tools;
};
ToolRegistry::ToolRegistry() : d(std::make_unique<Impl>()) {}
ToolRegistry::~ToolRegistry() = default;
void ToolRegistry::add(Tool tool) {
    static const agent_text::Pattern name("^[A-Za-z0-9_.:-]{1,128}$");
    if (!name.search(tool.definition.name).matched() || (!tool.execute && !tool.prepare))
        throw Error(ErrorCode::InvalidArgument, "Tool name and implementation are required");
    if (tool.definition.inputSchema.empty()) tool.definition.inputSchema = {{"type", "object"}};
    if (ii::json::serialize(tool.definition.inputSchema).size() > 1024 * 1024
        || ii::json::serialize(tool.definition.outputSchema).size() > 1024 * 1024)
        throw Error(ErrorCode::ResourceLimit, "Tool schema exceeds 1 MiB");
    auto entry = std::make_shared<Entry>(Entry{tool, compile(tool.definition.inputSchema), {}});
    if (!tool.definition.outputSchema.empty()) entry->output = compile(tool.definition.outputSchema);
    std::unique_lock lock(d->mutex);
    if (!d->tools.emplace(tool.definition.name, std::move(entry)).second)
        throw Error(ErrorCode::AlreadyExists, "Tool already registered: " + tool.definition.name);
}
void ToolRegistry::remove(const std::string& name) { std::unique_lock lock(d->mutex); d->tools.erase(name); }
void ToolRegistry::replace(const std::vector<std::string>& names, std::vector<Tool> tools) {
    ToolRegistry additions;
    for (auto& tool : tools) additions.add(std::move(tool));
    std::map<std::string, std::shared_ptr<const Entry>> replacement;
    {
        std::unique_lock lock(d->mutex);
        replacement = d->tools;
        for (const auto& name : names) replacement.erase(name);
        for (const auto& [name, entry] : additions.d->tools)
            if (!replacement.emplace(name, entry).second)
                throw Error(ErrorCode::AlreadyExists, "Tool already registered: " + name);
        d->tools.swap(replacement);
    } // Release removed handlers outside the registry lock.
}
std::vector<ToolDefinition> ToolRegistry::definitions(bool all) const {
    std::shared_lock lock(d->mutex); std::vector<ToolDefinition> out;
    for (const auto& [name, entry] : d->tools) if (all || !entry->tool.definition.deferred) out.push_back(entry->tool.definition);
    return out;
}
std::shared_ptr<const ToolRegistry::Entry> ToolRegistry::resolve(const std::string& name) const {
    std::shared_lock lock(d->mutex);
    const auto it = d->tools.find(name);
    if (it == d->tools.end()) throw Error(ErrorCode::NotFound, "Unknown tool: " + name);
    return it->second;
}
Tool ToolRegistry::get(const std::string& name) const { return resolve(name)->tool; }
std::shared_ptr<ToolRegistry> ToolRegistry::snapshot() const {
    auto result = std::make_shared<ToolRegistry>();
    std::shared_lock lock(d->mutex); result->d->tools = d->tools;
    return result;
}
void ToolRegistry::validateInput(const std::string& name, const ii::json::Object& input) const {
    resolve(name)->validateInput(input);
}
void ToolRegistry::validateOutput(const std::string& name, const ii::json::Object& output) const {
    resolve(name)->validateOutput(output);
}
std::vector<std::string> PermissionPolicy::workingDirectories(const ToolContext& context) const {
    context.cancellation.throwIfCancelled();std::vector<std::string> paths;
    if(!context.workingDirectory.empty()) {
        paths.push_back(iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(context.workingDirectory).absolute()).lexically_normal()));
        const auto canonical=iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical();
        if(!canonical.empty())paths.push_back(canonical);
    }
    agent_text::unique(paths);return paths;
}
RulePolicy::RulePolicy(PermissionMode mode, std::vector<PermissionRule> rules) : mode_(mode) {
    std::vector<std::string> all;
    for (const auto& rule : rules) { for (const auto& pattern : parsePermissionRules({rule.toolPattern})) { auto item=rule;item.toolPattern=pattern;rules_.push_back(item); all.push_back(pattern); } }
    parsePermissionRules(all);
}
ii::json::Object RulePolicy::describe(const ToolContext& context) const {
    context.cancellation.throwIfCancelled();
    const auto effective=context.permissionMode.value_or(mode_);
    const std::string mode=effective==PermissionMode::AcceptEdits?"acceptEdits":effective==PermissionMode::DontAsk?"dontAsk"
        :effective==PermissionMode::Bypass?"bypassPermissions":effective==PermissionMode::Plan?"plan":"default";
    ii::json::Array rules;
    for(const auto& rule:rules_)rules.push_back(ii::json::Object{{"rule",rule.toolPattern},{"behavior",rule.behavior==PermissionBehavior::Allow?"allow":rule.behavior==PermissionBehavior::Deny?"deny":"ask"},
        {"source",rule.source.empty()?std::string("host"):rule.source},{"root_directory",rule.rootDirectory},{"settings_syntax",rule.settingsSyntax}});
    return {{"provider","rules"},{"mode",mode},{"rules",rules},{"inspection_supported",true},
        {"working_directories",ii::json::string_array(workingDirectories(context))}};
}
PermissionDecision RulePolicy::decide(const ToolDefinition& tool, const ii::json::Object& args, const ToolContext& context) const {
    const auto mode=context.permissionMode.value_or(mode_);
    std::optional<PermissionBehavior> matched;
    std::vector<PermissionRule> denies, asks, allows;
    for(const auto& rule:parsePermissionRules(context.allowedTools)) allows.push_back({rule,PermissionBehavior::Allow});
    for (const auto& rule : rules_) {
        if (rule.behavior == PermissionBehavior::Deny) denies.push_back(rule);
        else if (rule.behavior == PermissionBehavior::Ask) asks.push_back(rule);
        else allows.push_back(rule);
    }
    if (detail::permissionRulesMatch(denies, tool, args, context, false)) return {PermissionBehavior::Deny, "Explicit tool deny rule"};
    const bool taskState = tool.metadata["source"] == "builtin.task"
        && std::set<std::string>{"TaskCreate", "TaskGet", "TaskList", "TaskUpdate", "TaskClaim", "TodoWrite", "TodoRead"}.contains(tool.name);
    const bool stopOwnShell = tool.name == "TaskStop" && tool.metadata["source"] == "builtin.shell.control";
    const bool memoryControl=tool.metadata["source"]=="builtin.memory.control"&&std::set<std::string>{
        "iiLocalLLM.agent.memory.extract","iiLocalLLM.agent.memory.extraction.status","iiLocalLLM.agent.memory.extraction.cancel",
        "iiLocalLLM.agent.memory.dream","iiLocalLLM.agent.memory.dream.status","iiLocalLLM.agent.memory.dream.cancel"}.contains(tool.name);
    const bool planControl=tool.metadata["source"]=="builtin.plan"&&std::set<std::string>{"EnterPlanMode","ExitPlanMode"}.contains(tool.name);
    const bool engineControl=(tool.metadata["source"]=="builtin.agent.control"&&std::set<std::string>{"iiLocalLLM.agent.run","iiLocalLLM.agent.compact","iiLocalLLM.agent.inputs.run"}.contains(tool.name))
        ||(tool.metadata["source"]=="builtin.checkpoint.control"&&std::set<std::string>{"iiLocalLLM.agent.checkpoints.create","iiLocalLLM.agent.checkpoints.rewind"}.contains(tool.name))
        ||(tool.metadata["source"]=="builtin.session.control"&&tool.name=="iiLocalLLM.agent.clear")
        ||(tool.metadata["source"]=="builtin.input.control"&&std::set<std::string>{"iiLocalLLM.agent.inputs.enqueue","iiLocalLLM.agent.inputs.remove"}.contains(tool.name));
    const bool ownPlan=!context.planFilePath.empty()&&context.planModeActive&&tool.metadata["source"]=="builtin.workspace"
        &&std::set<std::string>{"Write","Edit"}.contains(tool.name)&&tool.metadata["canonical_path"]==context.planFilePath;
    if (mode == PermissionMode::Plan && !tool.readOnly && !taskState && !stopOwnShell && !ownPlan && !planControl && !engineControl && !memoryControl)
        return {PermissionBehavior::Deny, "Plan mode allows read-only tools, the owned plan file, internal task state and stopping owned executions"};
    if (detail::permissionRulesMatch(asks, tool, args, context, false)) matched = PermissionBehavior::Ask;
    else if (detail::permissionRulesMatch(allows, tool, args, context, true)) matched = PermissionBehavior::Allow;
    auto decision = matched.value_or(mode == PermissionMode::Bypass || (tool.readOnly && tool.name != "WebFetch") || taskState || stopOwnShell || ownPlan || memoryControl
        || (mode == PermissionMode::AcceptEdits && tool.editsFiles) ? PermissionBehavior::Allow : PermissionBehavior::Ask);
    if (decision == PermissionBehavior::Ask && mode == PermissionMode::DontAsk) decision = PermissionBehavior::Deny;
    return {decision, matched ? "Tool permission rule (host or current invocation)" : "Session permission mode"};
}
ToolRunner::ToolRunner(std::shared_ptr<ToolRegistry> registry, std::shared_ptr<const PermissionPolicy> policy, ToolRunnerOptions options)
    : registry_(std::move(registry)), policy_(std::move(policy)), options_(std::move(options)) {
    if (!registry_ || !policy_ || options_.maxResultCharacters < 1) throw Error(ErrorCode::InvalidArgument, "Invalid tool runner configuration");
}
void PermissionPolicy::applyUpdates(const ii::json::Array&,const ToolContext&) const {
    throw Error(ErrorCode::RuntimeUnavailable,"Permission updates require a trusted host handler or mutable policy");
}
bool ToolRunner::concurrencySafe(const ToolCall& call) const {
    try { const auto entry = registry_->resolve(call.name); entry->validateInput(call.arguments); const auto& tool = entry->tool;
        // Input-changing hooks can change the scheduling classification. Serialize those runs.
        return !tool.completesRun && options_.hooks.empty() && !options_.permissionResponse && !options_.permissionRequests
            && (tool.canRunConcurrently ? tool.canRunConcurrently(call.arguments) : tool.definition.concurrencySafe);
    } catch (...) { return false; }
}
ToolResult ToolRunner::run(ToolCall call, const ToolContext& suppliedContext, const EventCallback& callback) const {
    auto context=suppliedContext;
    context.procedureToolCallId=call.id;
    ProcedureScope toolProcedure("tool",context,toJson(call),callback);
    context.procedureId=toolProcedure.id().empty()?context.procedureId:toolProcedure.id();
    ToolResult result;
    ii::json::Object hookContext;
    std::shared_ptr<ModelHookContext> modelContext;
    if(!options_.hooks.empty()) {
        modelContext=std::make_shared<ModelHookContext>();modelContext->model=options_.hookModel;
        modelContext->modelName=options_.hookModelName;modelContext->session=context.sessionSnapshot;
        modelContext->registry=registry_->snapshot();modelContext->tools=modelContext->registry->definitions();modelContext->policy=policy_;
        modelContext->executionContext=context;modelContext->executionContext.progress={};modelContext->executionContext.permissionRequests={};
        modelContext->agentExecutor=options_.hookAgent;
    }
    auto hookEvents=[&](const HookResult& value) {
        for(const auto& diagnostic:value.diagnostics)event(callback,EventKind::Hook,context,call,{},diagnostic.object());
        if(value.stop)throw Error(ErrorCode::Cancelled,value.stopReason.empty()?std::string("Stopped by hook"):value.stopReason);
    };
    std::string beforeFeedback;
    bool mcpOutputEligible=false;
    try {
        context.cancellation.throwIfCancelled();
        if(options_.planning)context=options_.planning->scope(std::move(context),*policy_);
        if(modelContext){modelContext->executionContext=context;modelContext->executionContext.progress={};modelContext->executionContext.permissionRequests={};}
        const auto entry = registry_->resolve(call.name);
        const auto& tool = entry->tool;
        auto assess=[&] {
            if(!context.decisionGate||!context.decisionGate->options().enabled||detail::decisionControl(tool.definition))return;
            const auto candidate=detail::decisionCandidate(call,tool.definition.description);
            const auto& receipt=context.decisionReceipt;
            if(receipt&&receipt->sessionId==context.sessionId&&receipt->runId==context.runId
                &&receipt->candidate.id==candidate.id&&receipt->candidate.name==candidate.name&&receipt->candidate.arguments==candidate.arguments
                &&receipt->report.selectedCandidateId==candidate.id)return;
            const auto report=detail::decide({"tool",context.sessionId,context.runId,context.procedureAgentId,{},context.workingDirectory,{candidate}},context,callback);
            if(!report.execute())throw detail::DeferredDecision{toJson(report)};
            auto bound=std::make_shared<DecisionReceipt>();bound->sessionId=context.sessionId;bound->runId=context.runId;bound->candidate=candidate;bound->report=report;context.decisionReceipt=std::move(bound);
        };
        ProcedureScope validation("tool_validation",context,{{"pass","initial"},{"arguments",call.arguments}},callback);
        entry->validateInput(call.arguments);
        if (tool.validate) tool.validate(call.arguments, context);
        validation.returned({{"valid",true}});
        assess();
        if(!options_.hooks.empty()) {
            hookContext={{"cwd",context.workingDirectory},{"permission_mode",policy_->describe(context)["mode"].text("unknown")}};
            hookContext["transcript_path"]=context.transcriptPath;
        }
        std::optional<PermissionDecision> hookPermission;
        for (const auto& hook : options_.hooks) {
            context.cancellation.throwIfCancelled();
            const auto r = hook({HookKind::BeforeTool, context.sessionId, context.runId, call, {}, {},hookContext,modelContext}, context.cancellation);
            hookEvents(r);
            if (r.block) throw Error(ErrorCode::InvalidArgument, "Pre-tool hook blocked execution: " + r.feedback);
            if (r.updatedArguments) {
                if (tool.definition.metadata.field("iimagent.preserve_arguments").flag() && *r.updatedArguments != call.arguments)
                    throw Error(ErrorCode::InvalidArgument, "This tool does not permit argument rewriting");
                call.arguments = *r.updatedArguments;
            }
            if(r.permission) {
                auto priority=[](PermissionBehavior b){return b==PermissionBehavior::Deny?3:b==PermissionBehavior::Ask?2:1;};
                if(!hookPermission||priority(r.permission->behavior)>=priority(hookPermission->behavior))hookPermission=r.permission;
            }
            if(!r.feedback.empty()) {if(!beforeFeedback.empty())beforeFeedback+='\n';beforeFeedback+=r.feedback;}
        }
        ProcedureScope revalidation("tool_validation",context,{{"pass","after_hooks"},{"arguments",call.arguments}},callback);
        entry->validateInput(call.arguments);
        if (tool.validate) tool.validate(call.arguments, context);
        revalidation.returned({{"valid",true},{"arguments",call.arguments}});
        assess();
        context.workingDirectories=policy_->workingDirectories(context);
        if(hookPermission&&hookPermission->behavior==PermissionBehavior::Allow)context.allowedTools.push_back(call.name);
        auto prepare=[&] {
            auto value=tool.prepare?tool.prepare(call.arguments,context):PreparedTool{tool.definition,[&]{return tool.execute(call.arguments,context);}};
            if(!value.execute||value.definition.name!=tool.definition.name||value.definition.inputSchema!=tool.definition.inputSchema
                ||value.definition.outputSchema!=tool.definition.outputSchema)
                throw Error(ErrorCode::InvalidArgument,"Prepared tool changed identity/schema or omitted execution");
            return value;
        };
        ProcedureScope preparation("tool_preparation",context,{{"arguments",call.arguments}},callback);
        auto prepared=prepare();preparation.returned(toJson(prepared.definition));
        ProcedureScope permissionProcedure("permission",context,{{"arguments",call.arguments}},callback);
        auto decide=[&] {
            if(context.planModeActive) {
                auto planContext=context;planContext.permissionMode=PermissionMode::Plan;
                const auto boundary=RulePolicy(PermissionMode::Plan).decide(prepared.definition,call.arguments,planContext);
                if(boundary.behavior==PermissionBehavior::Deny)return boundary;
            }
            auto permissionContext=context;
            // Native conversation controls delegate their actual tools into
            // the Engine. Preserve the host's base permission on the wrapper;
            // its inner model tools still receive the current plan scope.
            if(context.planModeActive&&std::set<std::string>{"builtin.agent.control","builtin.session.control","builtin.input.control"}
                .contains(prepared.definition.metadata["source"].text()))permissionContext.permissionMode=suppliedContext.permissionMode;
            return policy_->decide(prepared.definition,call.arguments,permissionContext);
        };
        auto decision = decide();
        if(hookPermission&&(hookPermission->behavior==PermissionBehavior::Deny
            ||(hookPermission->behavior==PermissionBehavior::Ask&&decision.behavior!=PermissionBehavior::Deny)))decision=*hookPermission;
        if(tool.requiresPermission&&decision.behavior==PermissionBehavior::Allow) {
            const bool dontAsk=context.permissionMode==PermissionMode::DontAsk||policy_->describe(context)["mode"]=="dontAsk";
            decision={dontAsk?PermissionBehavior::Deny:PermissionBehavior::Ask,"This tool requires a reviewed host decision"};
        }
        if (tool.prepare) decision.reason += "\n" + prepared.definition.description + "\n"
            + std::string(ii::json::serialize(prepared.definition.metadata));
        bool allowed = decision.behavior == PermissionBehavior::Allow;
        if (decision.behavior == PermissionBehavior::Ask) {
            auto data = toJson(call);
            if (tool.prepare) data["permission_preview"] = toJson(prepared.definition);
            if(!decision.suggestions.empty())data["permission_suggestions"]=decision.suggestions;
            auto requestContext=hookContext;requestContext["permission_reason"]=decision.reason;
            requestContext["permission_mode"]=policy_->describe(context)["mode"].text("unknown");
            if(tool.prepare)requestContext["permission_preview"]=toJson(prepared.definition);
            if(!decision.suggestions.empty())requestContext["permission_suggestions"]=decision.suggestions;
            std::optional<PermissionResponse> response;
            const auto channel=context.permissionRequests?context.permissionRequests:options_.permissionRequests;
            if(channel) {
                const auto ticket=channel->begin(call,decision,context,tool.prepare?toJson(prepared.definition):ii::json::Object{});
                const auto localToken=CancellationToken::linkedTo(context.cancellation);
                struct LocalResult {ii::json::Array diagnostics;std::string feedback;bool won=false;};
                std::future<LocalResult> local;
                ii::json::Object resolution;
                try {
                    if(!options_.hooks.empty()||options_.permissionResponse||options_.permission) {
                        local=std::async(std::launch::async,[&] {
                            LocalResult result;
                            try {
                                std::optional<PermissionResponse> answer;std::string source="hook";
                                for(const auto& hook:options_.hooks) {
                                    localToken.throwIfCancelled();
                                    const auto value=hook({HookKind::PermissionRequest,context.sessionId,context.runId,call,{},decision.reason,requestContext,modelContext},localToken);
                                    for(const auto& diagnostic:value.diagnostics)result.diagnostics.push_back(diagnostic);
                                    if(!value.feedback.empty()){if(!result.feedback.empty())result.feedback+='\n';result.feedback+=value.feedback;}
                                    if(value.stop)answer=PermissionResponse{PermissionBehavior::Deny,value.stopReason,{}, {},true};
                                    else if(value.block)answer=PermissionResponse{PermissionBehavior::Deny,value.feedback};
                                    else if(value.permissionResponse)answer=value.permissionResponse;
                                    if(answer)break;
                                }
                                localToken.throwIfCancelled();auto localContext=context;localContext.cancellation=localToken;
                                if(!answer&&options_.permissionResponse){source="host_callback";answer=options_.permissionResponse(call,decision,localContext);}
                                if(!answer&&options_.permission){source="host_callback";answer=PermissionResponse{options_.permission(call,decision,localContext)?PermissionBehavior::Allow:PermissionBehavior::Deny};}
                                if(answer)result.won=channel->settle(ticket,*answer,source);
                            }catch(const std::exception& error) {
                                if(!localToken.isCancelled()) {
                                    result.diagnostics.push_back(ii::json::Object{{"hook_event_name","PermissionRequest"},{"outcome","handler_error"},{"message",std::string(error.what())}});
                                    result.won=channel->settle(ticket,{PermissionBehavior::Deny,"Permission handler failed"},"handler_error");
                                }
                            }catch(...) {
                                if(!localToken.isCancelled())result.won=channel->settle(ticket,{PermissionBehavior::Deny,"Unknown permission handler failure"},"handler_error");
                            }
                            return result;
                        });
                    }
                    event(callback,EventKind::PermissionRequested,context,call,decision.reason,ticket.request);
                    response=channel->wait(ticket,context.cancellation,&resolution);localToken.cancel();
                    if(local.valid()) {
                        const auto result=local.get();
                        for(const auto& diagnostic:result.diagnostics)event(callback,EventKind::Hook,context,call,{},diagnostic.object());
                        if(result.won&&!result.feedback.empty()){if(!beforeFeedback.empty())beforeFeedback+='\n';beforeFeedback+=result.feedback;}
                    }
                    event(callback,EventKind::PermissionResolved,context,call,{},resolution);
                }catch(...) {
                    localToken.cancel();channel->dismiss(ticket);
                    if(local.valid())try{(void)local.get();}catch(...){}
                    // Preserve the original failure even if the observer also throws.
                    try {if(resolution.empty())(void)channel->wait(ticket,{},&resolution);
                        event(callback,EventKind::PermissionResolved,context,call,{},resolution);}catch(...){}
                    throw;
                }
            } else {
                event(callback, EventKind::PermissionRequested, context, call, decision.reason, data);
                for(const auto& hook:options_.hooks) {
                    context.cancellation.throwIfCancelled();
                    const auto r=hook({HookKind::PermissionRequest,context.sessionId,context.runId,call,{},decision.reason,requestContext,modelContext},context.cancellation);
                    hookEvents(r);
                    if(!r.feedback.empty()){if(!beforeFeedback.empty())beforeFeedback+='\n';beforeFeedback+=r.feedback;}
                    if(r.block)response=PermissionResponse{PermissionBehavior::Deny,r.feedback};
                    else if(r.permissionResponse)response=r.permissionResponse;
                    if(response)break;
                }
                context.cancellation.throwIfCancelled();
                if(!response&&options_.permissionResponse)response=options_.permissionResponse(call,decision,context);
                if(!response)response=PermissionResponse{options_.permission&&options_.permission(call,decision,context)?PermissionBehavior::Allow:PermissionBehavior::Deny};
            }
            context.cancellation.throwIfCancelled();detail::validatePermissionResponse(*response);
            allowed=response->behavior==PermissionBehavior::Allow;
            if(!response->message.empty())decision.reason=response->message;
            if(response->interrupt) {
                context.cancellation.cancel();throw Error(ErrorCode::Cancelled,response->message.empty()?std::string("Permission denied with interrupt"):response->message);
            }
            if(allowed) {
                context.approvedToolPreview=prepared.definition.metadata;
                auto reprepare=[&] {
                    context.workingDirectories=policy_->workingDirectories(context);
                    entry->validateInput(call.arguments);if(tool.validate)tool.validate(call.arguments,context);assess();prepared=prepare();
                };
                auto checkDeny=[&] {
                    const auto current=decide();
                    if(current.behavior==PermissionBehavior::Deny)throw Error(ErrorCode::InvalidArgument,"Tool permission denied: "+current.reason);
                };
                if(response->updatedArguments){
                    if(tool.definition.metadata.field("iimagent.preserve_arguments").flag() && *response->updatedArguments!=call.arguments)
                        throw Error(ErrorCode::InvalidArgument,"This tool does not permit argument rewriting");
                    call.arguments=*response->updatedArguments;entry->validateInput(call.arguments);
                }
                if(!response->updatedPermissions.empty()) {
                    if(options_.permissionUpdates)options_.permissionUpdates(response->updatedPermissions,context);
                    else policy_->applyUpdates(response->updatedPermissions,context);
                    context.cancellation.throwIfCancelled();
                    reprepare();
                } else if(response->updatedArguments)reprepare();
                checkDeny();
            }
        }
        permissionProcedure.returned({{"allowed",allowed},{"reason",decision.reason},{"arguments",call.arguments},{"target",toJson(prepared.definition)}});
        if (!allowed) throw Error(ErrorCode::InvalidArgument, "Tool permission denied: " + decision.reason);
        context.cancellation.throwIfCancelled();
        event(callback, EventKind::ToolStarted, context, call, {}, toJson(call));
        ProcedureScope execution("tool_execution",context,{{"arguments",call.arguments}},callback);
        result = options_.planning?options_.planning->execute(context,prepared.definition,prepared.execute):prepared.execute();
        context.cancellation.throwIfCancelled();
        if (!result.isError) entry->validateOutput(result.data);
        execution.returned({{"text",result.text},{"data",result.data},{"is_error",result.isError}});
        mcpOutputEligible=tool.isMcp&&!result.isError;
    } catch (const detail::DeferredDecision& deferred) {
        result={"Not executed: economic decision deferred this tool.",{{"not_executed",true},{"decision",deferred.report}},false};
        result.metadata={{"iilocal.decision_deferred",true},{"iilocal.decision",deferred.report}};
    } catch (const Error& e) {
        if (e.code() == ErrorCode::Cancelled || e.code() == ErrorCode::ConsumerFailure) throw;
        result = {std::string(e.what()), {{"error_code", iiLocalLLM::enumName(e.code())}}, true};
    } catch (const std::exception& e) { result = {std::string(e.what()), {}, true}; }
    catch (...) { result = {"Tool failed with an unknown exception", {}, true}; }
    if(!beforeFeedback.empty())result.text+='\n'+beforeFeedback;
    auto accumulatedFeedback=beforeFeedback;
    if(!result.metadata["iilocal.decision_deferred"].flag())for (const auto& hook : options_.hooks) {
        context.cancellation.throwIfCancelled();
        auto r = hook({HookKind::AfterTool, context.sessionId, context.runId, call, result, {},hookContext,modelContext}, context.cancellation);
        hookEvents(r);
        if(mcpOutputEligible&&!result.isError&&r.updatedMCPToolOutput) {
            try {
                if(const auto content=detail::mcpOutputContent(*r.updatedMCPToolOutput)) {
                    auto text=detail::mcpTextContent(*content);
                    if(!accumulatedFeedback.empty())text+='\n'+accumulatedFeedback;
                    result.text=std::move(text);result.content=*content;result.data={};
                }
            } catch(const Error& error) {
                event(callback,EventKind::Hook,context,call,{},{{"hook_event_name","PostToolUse"},{"outcome","non_blocking_error"},
                    {"error_code",enumName(error.code())},{"error",std::string(error.what())}});
            }
        }
        if (!r.feedback.empty()) {
            result.text += "\n" + r.feedback;
            if(!accumulatedFeedback.empty())accumulatedFeedback+='\n';accumulatedFeedback+=r.feedback;
        }
        if (r.block) result.isError = true;
    }
    if (result.text.size() > options_.maxResultCharacters && !context.artifactsDirectory.empty()) {
        if (!iiFileProvider::fsio::ensureDirectory(context.artifactsDirectory)) throw Error(ErrorCode::StorageFailure, "Cannot create tool artifact directory");
        const auto path = iiFileProvider::fsio::PathInfo(context.artifactsDirectory).join(iiLocalLLM::detail::requestId() + ".txt");
        iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(path); const auto bytes = result.text;
        if (!agent_files::stage(file,filePathForSave) || agent_files::write(file.device(),bytes) != bytes.size() || !file.commit().succeeded)
            throw Error(ErrorCode::StorageFailure, "Cannot persist large tool output");
        result.text = result.text.substr(0,options_.maxResultCharacters) + "\nFull output: " + path;
    }
    const auto effective=toolProcedure.returned({{"text",result.text},{"data",result.data},{"is_error",result.isError}},
        [registry=registry_,name=call.name,limit=options_.maxResultCharacters](const ii::json::Object& value){
            for(auto it=value.begin();it!=value.end();++it)if(!std::set<std::string>{"text","data","is_error"}.contains(it->first))throw Error(ErrorCode::InvalidArgument,"Unknown replacement tool return field");
            if(!value["text"].is_text()||!value["data"].is_object()||!value["is_error"].is_boolean()||value["text"].text().size()>limit)
                throw Error(ErrorCode::InvalidArgument,"Invalid replacement tool return");
            if(!value["is_error"].flag())registry->validateOutput(name,value["data"].object());
        });
    result.text=effective["text"].text();result.data=effective["data"].object();result.isError=effective["is_error"].flag();
    event(callback, EventKind::ToolFinished, context, call, result.text, {{"is_error", result.isError}, {"result", result.data},
        {"content", result.content}, {"metadata", result.metadata}});
    return result;
}
}
