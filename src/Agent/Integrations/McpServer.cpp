#include <algorithm>
#include <AgentText.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <vector>
#include <set>
#include <cstdint>
#include <memory>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iiMultimodalAgent/agent/DecisionProtocol.h>
#include <iiMultimodalAgent/agent/McpResult.h>
#include <chrono>
#include <cmath>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <condition_variable>

namespace iiMultimodalAgent::agent {
namespace {
using namespace std::chrono_literals;
std::string uuid() { return iiLocalLLM::detail::requestId(); }
ii::json::Object wireResult(const ToolResult& result) {
    auto content = result.content; std::vector<std::string> texts;
    for (const auto& v : content) if (v.object()["type"] == "text") texts.push_back(v.object()["text"].text());
    if (!result.text.empty() && ii::core::join_fields(texts, '\n') != result.text)
        content.insert(content.begin(), ii::json::Object{{"type", "text"}, {"text", result.text}});
    content = detail::withStructuredText(std::move(content), result.data);
    ii::json::Object value{{"content", content}, {"structuredContent", result.data}, {"isError", result.isError}};
    if (!result.metadata.empty()) value["_meta"] = result.metadata;
    return value;
}
ii::json::Object wireDefinition(const ToolDefinition& d, const std::string& appId) {
    ii::json::Object value{{"name", d.name}, {"description", d.description}, {"inputSchema", d.inputSchema},
        {"annotations", ii::json::Object{{"readOnlyHint", d.readOnly}}}};
    if (!d.outputSchema.empty()) value["outputSchema"] = d.outputSchema;
    ii::json::Object metadata;
    if (!appId.empty()) metadata["iisacc/appId"] = appId;
    if (d.metadata["requires_user_interaction"] == true) metadata["iisacc/userInteraction"] = true;
    if (!metadata.empty()) value["_meta"] = metadata;
    return value;
}
template<class Lock> void acquire(Lock& lock, const CancellationToken& token) {
    while (!lock.try_lock_for(10ms)) token.throwIfCancelled();
    token.throwIfCancelled();
}
EventCallback permissionEvents(const ToolContext& context) {
    return [progress=context.progress](const Event& event) {
        if(progress&&(event.kind==EventKind::Hook||event.kind==EventKind::PermissionRequested||event.kind==EventKind::PermissionResolved))
            progress({{"progress",1},{"message",enumName(event.kind)},{"_meta",ii::json::Object{{"iisacc/agentEvent",toJson(event)}}}});
    };
}
class Bridge : public std::enable_shared_from_this<Bridge> {
public:
    struct Conversation {
        std::timed_mutex mutex,identity;std::string id;bool resetting=false;std::vector<std::string> forkParents;
        std::map<std::string,CancellationToken> active;std::condition_variable_any changed;
        std::shared_ptr<PermissionRequests> permissionRequests;
        std::shared_ptr<AsyncHookScope> hooks=std::make_shared<AsyncHookScope>();
    };
    struct Invocation {
        std::shared_ptr<Conversation> conversation;std::string id;CancellationToken token;
        Invocation(std::shared_ptr<Conversation> owner,std::string id,const CancellationToken& parent)
            :conversation(std::move(owner)),id(std::move(id)),token(CancellationToken::linkedTo(parent)) {
            std::unique_lock lock(conversation->identity,std::defer_lock);acquire(lock,token);
            if(conversation->resetting)throw Error(ErrorCode::ModelInUse,"MCP conversation is being replaced");
            conversation->active.emplace(this->id,token);
        }
        ~Invocation(){std::lock_guard lock(conversation->identity);conversation->active.erase(id);conversation->changed.notify_all();}
    };
    std::shared_ptr<ToolRegistry> registry;
    std::shared_ptr<const PermissionPolicy> policy;
    McpServerOptions options;
    std::shared_timed_mutex execution;
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<Conversation>> conversations;
    Bridge(std::shared_ptr<ToolRegistry> r, std::shared_ptr<const PermissionPolicy> p, McpServerOptions o)
        : registry(std::move(r)), policy(std::move(p)), options(std::move(o)) {
        if (!registry || !policy || options.maxAgentTurns < 1 || options.maxAgentTurns > 1000 || options.maxAgentSessions < 1)
            throw Error(ErrorCode::InvalidArgument, "Invalid MCP tool bridge configuration");
        const auto workspace = iiFileProvider::fsio::PathInfo(options.workingDirectory).canonical();
        if (workspace.empty() || !iiFileProvider::fsio::PathInfo(workspace).directory()) throw Error(ErrorCode::InvalidArgument, "MCP bridge workspace must exist");
        options.workingDirectory = workspace;
        if (!options.artifactsDirectory.empty()) options.artifactsDirectory = iiFileProvider::fsio::PathInfo(options.artifactsDirectory).absolute();
        if (options.engine && options.model.empty()) throw Error(ErrorCode::InvalidArgument, "MCP agent model is required");
        if (options.engine && options.taskStore) throw Error(ErrorCode::InvalidArgument, "Use the Engine task store or an independent MCP task store, not both");
        if(options.tools.permissionRequests||(options.engine&&options.engine->permissionRequestsEnabled()))
            throw Error(ErrorCode::InvalidArgument,"MCP bridge assigns private permission channels; configure McpServerOptions.permissionRequests");
        if(options.permissionRequests){PermissionRequests validate(*options.permissionRequests);}
    }
    std::shared_ptr<Conversation> conversation(const std::string& session) {
        std::lock_guard lock(mutex);
        const auto found = conversations.find(session);
        if (found != conversations.end()) return found->second;
        if (conversations.size() >= size_t(options.maxAgentSessions)) throw Error(ErrorCode::QueueFull, "MCP agent session limit reached");
        auto value = std::make_shared<Conversation>();
        if(options.permissionRequests)value->permissionRequests=std::make_shared<PermissionRequests>(*options.permissionRequests);
        conversations.emplace(session, value); return value;
    }
    std::string sessionId(const std::shared_ptr<Conversation>& conversation, const CancellationToken& token, bool create = true, bool reset = false,ii::json::Object* cleared=nullptr,const std::string& current={}) {
        std::unique_lock guard(conversation->identity, std::defer_lock); acquire(guard, token);
        if(conversation->resetting)throw Error(ErrorCode::ModelInUse,"MCP conversation is being replaced");
        if (reset && !conversation->id.empty()) {
            const auto previous=conversation->id;conversation->resetting=true;
            for(const auto& [id,active]:conversation->active)if(id!=current)active.cancel();
            conversation->changed.wait(guard,[&]{return conversation->active.empty()||(conversation->active.size()==1&&conversation->active.contains(current));});
            guard.unlock();
            ii::json::Object report;
            try {report=options.engine->clearSession(previous,token);}
            catch(...){guard.lock();conversation->resetting=false;throw;}
            guard.lock();conversation->resetting=false;
            if(!report["session_id"].text().empty())conversation->id=report["session_id"].text();
            if(cleared)*cleared=report;
            return conversation->id;
        }
        if (create && (conversation->id.empty() || reset))
            conversation->id = options.engine->createSession(options.model, options.workingDirectory, options.systemPrompt).id;
        return conversation->id;
    }
    void closeConnection(const std::string& connection) {
        std::string owner = connection; std::shared_ptr<Conversation> current;
        { std::lock_guard guard(mutex); const auto found = conversations.find(connection);
            if (found != conversations.end()) { current = found->second; conversations.erase(found); } }
        if(current&&current->permissionRequests)current->permissionRequests->close();
        if(current)current->hooks->close();
        if (options.engine) {
            if (!current) return;
            owner = sessionId(current, {}, false); if (owner.empty()) return;
            options.engine->endSession(owner,"other");
            std::vector<std::string> parents;{std::lock_guard guard(current->identity);parents=current->forkParents;}
            for(const auto& parent:parents)options.engine->endSession(parent,"other");return;
        }
        stopShells(owner);
    }
    void stopShells(const std::string& owner) {
        if (options.engine) { try { options.engine->stopSubagents(owner); } catch (const Error&) {} }
        // This is host lifecycle cleanup, independent of the model's stop rule.
        // Native lists put every active job first (at most 64).
        try {
            const auto list = registry->get("ShellTaskList"), stop = registry->get("TaskStop");
            if (list.definition.metadata["source"] != "builtin.shell.control" || stop.definition.metadata["source"] != "builtin.shell.control") return;
            const ToolContext context{owner, {}, options.workingDirectory};
            for (const auto& value : list.execute({{"limit", 100}}, context).data["tasks"].array()) {
                const auto task = value.object();
                if (task["status"] == "pending" || task["status"] == "running") {
                    try { stop.execute({{"task_id", task["task_id"]}}, context); } catch (const Error&) {}
                }
            }
        } catch (const Error&) {}
    }
    std::shared_ptr<ToolRegistry> snapshot() {
        auto frozen = registry->snapshot();
        auto self = shared_from_this();
        if (options.taskStore)
            for (auto tool : taskTools(options.taskStore, {}, false)) frozen->add(std::move(tool));
        Tool permissions;permissions.definition.name="iiLocalLLM.agent.permissions.get";
        permissions.definition.description="Inspect current host permission settings and source metadata. Does not change policy or expose unrelated settings values.";
        permissions.definition.readOnly=true;permissions.definition.concurrencySafe=true;
        permissions.definition.inputSchema={{"type","object"},{"additionalProperties",false},{"properties",ii::json::Object{}}};
        permissions.execute=[self](const ii::json::Object&,const ToolContext& context) {
            if(self->options.engine)return ToolResult{"Host permission settings",self->options.engine->permissions(
                self->sessionId(self->conversation(context.sessionId),context.cancellation),context.cancellation)};
            return ToolResult{"Host permission settings",self->policy->describe(context)};
        };
        frozen->add(std::move(permissions));
        if (!options.engine) return frozen;
        if(auto history=options.engine->sessionSearchTool())frozen->add(std::move(*history));
        if(auto web=options.engine->webFetchTool())frozen->add(std::move(*web));
        if(auto lsp=options.engine->lspTool()) {
            frozen->add(std::move(*lsp));
            Tool status;status.definition.name="iiLocalLLM.agent.lsp.status";status.definition.description="Inspect this connection's language server state and current document diagnostics.";
            status.definition.inputSchema={{"type","object"},{"properties",ii::json::Object{}},{"additionalProperties",false}};
            status.definition.readOnly=true;status.definition.concurrencySafe=true;status.definition.metadata={{"source","builtin.lsp.control"}};
            status.execute=[self](const ii::json::Object&,const ToolContext& context){auto value=self->options.engine->lspStatus(context.sessionId,context.cancellation);return ToolResult{std::string(ii::json::serialize(value)),value};};
            frozen->add(std::move(status));
        }
        if(options.engine->worktreesEnabled()) {
            for(const auto& name:{"EnterWorktree","ExitWorktree"})frozen->add(*options.engine->worktreeTool(name));
            Tool status;status.definition.name="iiLocalLLM.agent.worktrees.status";status.definition.description="Inspect this connection owner's active and retained worktrees, changed files and new commits.";
            status.definition.inputSchema={{"type","object"},{"properties",ii::json::Object{}},{"additionalProperties",false}};
            status.definition.readOnly=true;status.definition.concurrencySafe=true;status.definition.metadata={{"source","builtin.worktree.control"}};
            status.execute=[self](const ii::json::Object&,const ToolContext& context){auto value=self->options.engine->worktreeStatus(context.sessionId,context.cancellation);return ToolResult{std::string(ii::json::serialize(value)),value};};
            frozen->add(std::move(status));
        }
        if(options.engine->fileCheckpointsEnabled())for(const std::string action:{"list","create","rewind"}){
            Tool control;control.definition.name="iiLocalLLM.agent.checkpoints."+action;
            control.definition.description="Inspect, create or rewind file checkpoints owned by this MCP connection. Rewind preserves the conversation and checks native file permissions.";
            control.definition.readOnly=action=="list";control.definition.concurrencySafe=false;
            control.definition.metadata={{"source","builtin.checkpoint.control"}};
            ii::json::Object properties;if(action=="rewind")properties={{"message_id",ii::json::Object{{"type","string"},{"minLength",36},{"maxLength",36}}},{"dry_run",ii::json::Object{{"type","boolean"}}}};
            control.definition.inputSchema={{"type","object"},{"properties",properties},{"additionalProperties",false}};
            if(action=="rewind")control.definition.inputSchema["required"]=ii::json::Array{"message_id"};
            control.execute=[self,action](const ii::json::Object& args,const ToolContext& context){
                const auto owner=self->sessionId(self->conversation(context.sessionId),context.cancellation);
                if(action=="rewind")return self->options.engine->rewindFiles(owner,args["message_id"].text(),args["dry_run"].flag(),context.cancellation,permissionEvents(context),context.permissionRequests);
                const auto result=action=="list"?self->options.engine->fileCheckpoints(owner,context.cancellation):self->options.engine->checkpointFiles(owner,context.cancellation);
                return ToolResult{std::string(ii::json::serialize(result)),result};
            };frozen->add(std::move(control));
        }
        options.engine->bindProjectMemoryTools(*frozen,false);
        if(options.engine->projectMemoryEnabled()) {
            Tool memory;memory.definition={"iiLocalLLM.agent.memory.get","Inspect this connection owner's project memory index and search topic metadata/content. query is a case-insensitive literal.",
                {{"type","object"},{"additionalProperties",false},{"properties",ii::json::Object{{"query",ii::json::Object{{"type","string"},{"maxLength",512}}}}}},
                {},true,true,false,false,{{"source","builtin.memory.control"}}};
            memory.execute=[self](const ii::json::Object& args,const ToolContext& context) {
                const auto owner=self->sessionId(self->conversation(context.sessionId),context.cancellation);
                return ToolResult{"Project memory",self->options.engine->memory(owner,args["query"].text(),context.cancellation)};
            };frozen->add(std::move(memory));
            if(options.engine->memoryExtractionEnabled())for(const auto& action:std::vector<std::string>{"extract","extraction.status","extraction.cancel"}) {
                Tool tool;tool.definition={"iiLocalLLM.agent.memory."+action,
                    action=="extract"?"Queue memory extraction from this connection's latest completed parent conversation; returns a job receipt.":
                    action=="extraction.status"?"Inspect this connection's bounded extraction status, saved paths and usage.":"Cancel this connection's active and pending memory extraction.",
                    {{"type","object"},{"additionalProperties",false},{"properties",ii::json::Object{}}},{},action=="extraction.status",true,false,false,{{"source","builtin.memory.control"}}};
                if(action=="extraction.status")tool.definition.inputSchema["properties"]=ii::json::Object{
                    {"offset",ii::json::Object{{"type","integer"},{"minimum",0},{"maximum",4096}}},
                    {"limit",ii::json::Object{{"type","integer"},{"minimum",1},{"maximum",32}}}};
                tool.execute=[self,action](const ii::json::Object& args,const ToolContext& context) {
                    const auto owner=self->sessionId(self->conversation(context.sessionId),context.cancellation);
                    return ToolResult{"Memory extraction",action=="extract"?self->options.engine->extractMemory(owner,context.cancellation):
                        action=="extraction.status"?self->options.engine->memoryExtractionStatus(owner,args["offset"].int32(),args["limit"].int32(32)):self->options.engine->cancelMemoryExtraction(owner)};
                };frozen->add(std::move(tool));
            }
            if(options.engine->memoryDreamAvailable())for(const auto& action:std::vector<std::string>{"dream","dream.status","dream.cancel"}) {
                Tool tool;tool.definition={"iiLocalLLM.agent.memory."+action,
                    action=="dream"?"Queue project memory consolidation from this connection's latest completed parent context; bypasses time/session gates but respects the project process lock.":
                    action=="dream.status"?"Inspect this connection's consolidation phase, recent turns, saved paths and usage.":"Cancel this connection's active and pending memory consolidation.",
                    {{"type","object"},{"additionalProperties",false},{"properties",ii::json::Object{}}},{},action=="dream.status",true,false,false,{{"source","builtin.memory.control"}}};
                if(action=="dream.status")tool.definition.inputSchema["properties"]=ii::json::Object{
                    {"offset",ii::json::Object{{"type","integer"},{"minimum",0},{"maximum",4096}}},
                    {"limit",ii::json::Object{{"type","integer"},{"minimum",1},{"maximum",8}}}};
                tool.execute=[self,action](const ii::json::Object& args,const ToolContext& context) {
                    const auto owner=self->sessionId(self->conversation(context.sessionId),context.cancellation);
                    return ToolResult{"Memory consolidation",action=="dream"?self->options.engine->consolidateMemory(owner,context.cancellation):
                        action=="dream.status"?self->options.engine->memoryDreamStatus(owner,args["offset"].int32(),args["limit"].int32(8)):self->options.engine->cancelMemoryDream(owner)};
                };frozen->add(std::move(tool));
            }
            if(options.engine->memoryRecallEnabled()) {
                Tool recall;recall.definition={"iiLocalLLM.agent.memory.recall","Select relevant project notes with the host's local model. Returns bounded historical context without running an app action.",
                    {{"type","object"},{"additionalProperties",false},{"properties",ii::json::Object{{"query",ii::json::Object{{"type","string"},{"minLength",1},{"maxLength",8192}}}}},{"required",ii::json::Array{"query"}}},
                    {},true,true,false,false,{{"source","builtin.memory.control"}}};
                recall.execute=[self](const ii::json::Object& args,const ToolContext& context) {
                    const auto owner=self->sessionId(self->conversation(context.sessionId),context.cancellation);
                    return ToolResult{"Recalled project memory",self->options.engine->recallMemory(owner,args["query"].text(),context.cancellation)};
                };frozen->add(std::move(recall));
            }
        }
        if(auto questions=options.engine->userQuestionTool())frozen->add(std::move(*questions));
        if(const auto plans=options.engine->planning()) {
            for(auto native:plans->tools(policy,false))frozen->add(std::move(native));
            Tool get;get.definition={"iiLocalLLM.agent.plan.get","Read this connection's owned plan and current approval state.",
                {{"type","object"},{"additionalProperties",false},{"properties",ii::json::Object{}}},{},true,true,false,false,{{"source","builtin.plan.control"}}};
            get.execute=[self](const ii::json::Object&,const ToolContext& c) {
                return ToolResult{"Session plan",self->options.engine->planStatus(self->sessionId(self->conversation(c.sessionId),c.cancellation),c.cancellation)};
            };frozen->add(std::move(get));
        }
        if (options.engine->subagentsEnabled()) for (auto definition : options.engine->subagentToolDefinitions()) {
            const auto nativeName = definition.name;
            const std::map<std::string, std::string> names{{"Agent", "run"}, {"AgentOutput", "output"}, {"AgentStop", "stop"}, {"AgentList", "list"}, {"AgentProfiles", "profiles"}};
            definition.name = "iiLocalLLM.agent.agents." + names.at(nativeName);
            definition.metadata = {{"source", nativeName == "Agent" ? "builtin.subagent.run" : "builtin.subagent.control"}};
            Tool tool; tool.definition = definition;
            tool.execute = [self, nativeName](const ii::json::Object& args, const ToolContext& context) {
                const auto id = self->sessionId(self->conversation(context.sessionId), context.cancellation);
                return self->options.engine->runSubagentTool(id, nativeName, args, context.cancellation,permissionEvents(context),context.permissionRequests);
            };
            frozen->add(std::move(tool));
        }
        if(options.engine->teamsEnabled())for(auto definition:options.engine->teamToolDefinitions()){
            const auto nativeName=definition.name;
            const std::map<std::string,std::string> names{{"TeamCreate","create"},{"TeamDelete","delete"},{"TeamStatus","status"},
                {"TeamInbox","inbox"},{"TeamWait","wait"},{"TeamStop","stop"},{"SendMessage","send"},{"Agent","spawn"}};
            if(!names.contains(nativeName))continue;
            definition.name="iiLocalLLM.agent.teams."+names.at(nativeName);definition.metadata={{"source","builtin.team.control"}};
            if(nativeName=="Agent"){
                auto properties=definition.inputSchema["properties"].object();
                const std::vector<std::string> supported{"name","team_name","prompt","description","subagent_type","model","max_turns","mode","run_in_background"};
                for(const auto& key:properties.keys())if(!std::ranges::contains(supported, key))properties.erase(key);
                definition.inputSchema["properties"]=properties;definition.inputSchema["required"]=ii::json::Array{"name","prompt"};
            }
            Tool tool;tool.definition=definition;tool.execute=[self,nativeName](const ii::json::Object& args,const ToolContext& context){
                const auto id=self->sessionId(self->conversation(context.sessionId),context.cancellation);
                return self->options.engine->runTeamTool(id,nativeName,args,context.cancellation,permissionEvents(context),context.permissionRequests);
            };
            if(nativeName=="SendMessage"){const auto execute=tool.execute;tool.prepare=[definition,execute](const ii::json::Object& a,const ToolContext& c){
                auto preview=definition;preview.readOnly=a["message"].is_text();return PreparedTool{preview,[execute,a,c]{return execute(a,c);}};};}
            frozen->add(std::move(tool));
        }
        if (options.engine->taskToolsEnabled()) for (auto definition : taskToolDefinitions(false)) {
            Tool tool; tool.definition = definition;
            tool.execute = [self, name = definition.name](const ii::json::Object& args, const ToolContext& context) {
                auto conversation = self->conversation(context.sessionId);
                const auto id = self->sessionId(conversation, context.cancellation);
                return self->options.engine->runTaskTool(id, name, args, context.cancellation,permissionEvents(context),context.permissionRequests);
            };
            frozen->add(std::move(tool));
        }
        Tool run;
        run.definition.name = "iiLocalLLM.agent.run";
        run.definition.metadata={{"source","builtin.agent.control"}};
        run.definition.description = "Run the configured local agent in this connection's private conversation and workspace. Use new_session to start a new conversation.";
        run.definition.inputSchema = {{"type", "object"}, {"additionalProperties", false},
            {"anyOf", ii::json::Array{ii::json::Object{{"required", ii::json::Array{"prompt"}}}, ii::json::Object{{"required", ii::json::Array{"skill"}}}, ii::json::Object{{"required", ii::json::Array{"content"}}}}},
            {"properties", ii::json::Object{{"prompt", ii::json::Object{{"type", "string"}, {"minLength", 1}, {"maxLength", 1048576}}},
                {"skill", ii::json::Object{{"type", "string"}, {"minLength", 1}, {"maxLength", 129}}},
                {"skill_arguments", ii::json::Object{{"type", "string"}, {"maxLength", 65536}}},
                {"content", ii::json::Object{{"type", "array"}, {"minItems", 1}, {"maxItems", 64}, {"items", ii::json::Object{{"type", "object"}}}}},
                {"new_session", ii::json::Object{{"type", "boolean"}}},
                {"context_paths", ii::json::Object{{"type", "array"}, {"maxItems", 128}, {"items", ii::json::Object{{"type", "string"}, {"minLength", 1}, {"maxLength", 4096}}}}},
                {"max_turns", ii::json::Object{{"type", "integer"}, {"minimum", 1}, {"maximum", options.maxAgentTurns}}}}}};
        run.definition.outputSchema = {{"type", "object"}, {"required", ii::json::Array{"run_id", "session_id", "text", "status", "turns", "usage"}},
            {"properties", ii::json::Object{{"run_id", ii::json::Object{{"type", "string"}}}, {"session_id", ii::json::Object{{"type", "string"}}},
                {"text", ii::json::Object{{"type", "string"}}}, {"status", ii::json::Object{{"type", "string"}}},
                {"turns", ii::json::Object{{"type", "integer"}}}, {"usage", ii::json::Object{{"type", "object"}}}}}};
        auto executeAgent = [self](const ii::json::Object& args, const ToolContext& context, bool compactOnly, bool queuedOnly = false) {
            auto conversation = self->conversation(context.sessionId);
            ii::json::Object cleared;
            // Clearing owns cancellation, so it must precede the per-run lock
            // held by an active foreground model call on this connection.
            if(args["new_session"].flag())self->sessionId(conversation,context.cancellation,true,true,&cleared,context.runId);
            std::unique_lock lock(conversation->mutex, std::defer_lock); acquire(lock, context.cancellation);
            const auto id = self->sessionId(conversation, context.cancellation, !compactOnly);
            if(!cleared.empty()&&!cleared["complete"].flag()) {
                RunResult failed;failed.sessionId=id;failed.status=RunStatus::Failed;failed.errorCode=ErrorCode::StorageFailure;
                failed.errorMessage="Conversation replacement requires attention; inspect clear.diagnostics before continuing.";
                auto data=toJson(failed);data["clear"]=cleared;return ToolResult{failed.errorMessage,data,true};
            }
            if (compactOnly && id.empty()) throw Error(ErrorCode::NotFound, "This MCP connection has no conversation to compact");
            RunRequest request{id, args["prompt"].text(), self->options.generation, args["max_turns"].int32(self->options.maxAgentTurns)};
            request.content=args["content"].array();
            request.permissionRequests=context.permissionRequests;
            request.skill = args["skill"].text(); request.skillArguments = args["skill_arguments"].text();
            for (const auto& path : args["context_paths"].array()) request.contextPaths.push_back(path.text());
            int progress = 0;
            auto observe = [&](const Event& event) {
                if (context.progress) context.progress({{"progress", ++progress}, {"message", enumName(event.kind)},
                    {"_meta", ii::json::Object{{"iisacc/agentEvent", toJson(event)}}}});
            };
            auto handle = compactOnly ? self->options.engine->compact({id, self->options.generation, args["instructions"].text()}, observe)
                : queuedOnly ? self->options.engine->runQueued(request, observe) : self->options.engine->run(request, observe);
            while (handle.result.wait_for(10ms) != std::future_status::ready)
                if (context.cancellation.isCancelled()) handle.cancel();
            const auto result = handle.result.get(); context.cancellation.throwIfCancelled();
            auto data=toJson(result);if(!cleared.empty())data["clear"]=cleared;
            return ToolResult{result.text.empty() ? result.errorMessage : result.text, data, result.status != RunStatus::Completed&&result.status!=RunStatus::Deferred};
        };
        run.execute = [executeAgent](const auto& args, const auto& context) { return executeAgent(args, context, false); };
        Tool compact;
        compact.definition.name = "iiLocalLLM.agent.compact";
        compact.definition.metadata={{"source","builtin.agent.control"}};
        compact.definition.description = "Summarize this connection's existing conversation, preserving original records and recent turns.";
        compact.definition.inputSchema = {{"type", "object"}, {"additionalProperties", false}, {"properties", ii::json::Object{
            {"instructions", ii::json::Object{{"type", "string"}, {"maxLength", 1048576}}}}}};
        compact.definition.outputSchema = run.definition.outputSchema;
        compact.execute = [executeAgent](const auto& args, const auto& context) { return executeAgent(args, context, true); };
        Tool queuedRun;
        queuedRun.definition = run.definition; queuedRun.definition.name = "iiLocalLLM.agent.inputs.run";
        queuedRun.definition.description = "Start this connection's idle agent from pending input. Does not create a placeholder user prompt.";
        auto queuedProperties = run.definition.inputSchema["properties"].object();
        queuedProperties.erase("prompt"); queuedProperties.erase("new_session");
        queuedProperties.erase("skill"); queuedProperties.erase("skill_arguments");
        queuedProperties.erase("content");
        queuedRun.definition.inputSchema = {{"type", "object"}, {"additionalProperties", false}, {"properties", queuedProperties}};
        queuedRun.execute = [executeAgent](const auto& args, const auto& context) { return executeAgent(args, context, false, true); };
        frozen->add(std::move(queuedRun));
        Tool clear;clear.definition.name="iiLocalLLM.agent.clear";
        clear.definition.description="Cancel this connection's foreground work, preserve background jobs, and start an empty conversation with SessionStart(clear). Does not invoke the model.";
        clear.definition.concurrencySafe=true;clear.definition.metadata={{"source","builtin.session.control"}};
        clear.definition.inputSchema={{"type","object"},{"additionalProperties",false},{"properties",ii::json::Object{}}};
        clear.execute=[self](const ii::json::Object&,const ToolContext& context) {
            ii::json::Object report;self->sessionId(self->conversation(context.sessionId),context.cancellation,false,true,&report);
            if(report.empty())throw Error(ErrorCode::NotFound,"This MCP connection has no conversation to clear");
            return ToolResult{report["complete"].flag()?"Conversation cleared.":"Conversation replacement requires attention; inspect diagnostics.",report,!report["complete"].flag()};
        };
        frozen->add(std::move(clear));
        Tool fork;fork.definition.name="iiLocalLLM.agent.fork";
        fork.definition.description="Fork this connection's idle conversation, including owned artifacts and file checkpoints, and switch to the new conversation. An optional through_message_id selects an inclusive complete message boundary. Running jobs are not copied.";
        fork.definition.metadata={{"source","builtin.session.fork"}};
        fork.definition.inputSchema={{"type","object"},{"additionalProperties",false},{"properties",ii::json::Object{{"through_message_id",ii::json::Object{{"type","string"},{"minLength",1}}}}}};
        fork.execute=[self](const ii::json::Object& args,const ToolContext& context){
            const auto owner=self->conversation(context.sessionId);std::unique_lock lock(owner->identity,std::defer_lock);acquire(lock,context.cancellation);
            if(owner->resetting||owner->active.size()!=1||!owner->active.contains(context.runId))throw Error(ErrorCode::ModelInUse,"Cannot fork a busy MCP conversation");
            if(owner->id.empty())throw Error(ErrorCode::NotFound,"This MCP connection has no conversation to fork");
            const auto session=self->options.engine->forkSession(owner->id,args["through_message_id"].text());
            owner->forkParents.push_back(owner->id);owner->id=session.id;
            return ToolResult{"Conversation forked.",{{"session_id",session.id},{"parent_session_id",session.parentSessionId},{"message_count",session.messages.size()},{"compaction_count",session.compactions.size()}}};
        };frozen->add(std::move(fork));
        Tool skills; skills.definition.name = "iiLocalLLM.agent.skills.list";
        skills.definition.metadata={{"source","builtin.agent.control"}};
        skills.definition.description = "List local skill metadata and unsupported features for this connection's agent. Does not load a model or execute a skill.";
        skills.definition.readOnly = true; skills.definition.concurrencySafe = true;
        skills.definition.inputSchema = {{"type", "object"}, {"additionalProperties", false}, {"properties", ii::json::Object{}}};
        skills.execute = [self](const ii::json::Object&, const ToolContext& context) {
            const auto id = self->sessionId(self->conversation(context.sessionId), context.cancellation);
            return ToolResult{"Local skill catalog", self->options.engine->skills(id, context.cancellation).toJson()};
        };
        frozen->add(std::move(skills));
        Tool plugins; plugins.definition.name="iiLocalLLM.agent.plugins.list";
        plugins.definition.metadata={{"source","builtin.agent.control"}};
        plugins.definition.description="List the host's configured plugin snapshot, component counts, dependency blocks and unsupported features. Server runtime state is separate.";
        plugins.definition.readOnly=true;plugins.definition.concurrencySafe=true;
        plugins.definition.inputSchema={{"type","object"},{"additionalProperties",false},{"properties",ii::json::Object{}}};
        plugins.execute=[self](const ii::json::Object&,const ToolContext&){return ToolResult{"Configured plugin snapshot",self->options.engine->plugins()};};
        frozen->add(std::move(plugins));
        const auto text = ii::json::Object{{"type", "string"}, {"minLength", 1}, {"maxLength", 65536}};
        const auto inputId = ii::json::Object{{"type", "string"}, {"minLength", 1}, {"maxLength", 128}};
        for (const std::string action : {"enqueue", "list", "remove"}) {
            Tool control; control.definition.name = "iiLocalLLM.agent.inputs." + action;
            control.definition.description = action == "enqueue" ? "Queue input in this connection's agent conversation, including during execution. now cooperatively interrupts; next waits for tools; later waits for the answer."
                : action == "list" ? "List this connection's pending input in priority order." : "Remove one input which has not yet been delivered.";
            control.definition.readOnly = action == "list"; control.definition.concurrencySafe = true;
            control.definition.metadata = {{"source", "builtin.input.control"}};
            ii::json::Object properties; ii::json::Array required;
            if (action == "enqueue") {
                properties = {{"text", text}, {"priority", ii::json::Object{{"type", "string"}, {"enum", ii::json::Array{"now", "next", "later"}}}},
                    {"kind", ii::json::Object{{"type", "string"}, {"enum", ii::json::Array{"prompt", "notification"}}}},
                    {"context_paths", run.definition.inputSchema["properties"].object()["context_paths"]},
                    {"content", run.definition.inputSchema["properties"].object()["content"]}};
                required.push_back("text");
            } else if (action == "remove") { properties = {{"input_id", inputId}}; required.push_back("input_id"); }
            else properties = {{"offset", ii::json::Object{{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000}}},
                {"limit", ii::json::Object{{"type", "integer"}, {"minimum", 1}, {"maximum", 100}}}};
            control.definition.inputSchema = {{"type", "object"}, {"additionalProperties", false}, {"properties", properties}, {"required", required}};
            if(action=="enqueue") {
                control.definition.inputSchema["required"]=ii::json::Array{};
                auto schemaText=properties["text"].object();schemaText.erase("minLength");properties["text"]=schemaText;
                control.definition.inputSchema["properties"]=properties;
                control.definition.inputSchema["anyOf"]=ii::json::Array{ii::json::Object{{"required",ii::json::Array{"text"}}},ii::json::Object{{"required",ii::json::Array{"content"}}}};
            }
            control.execute = [self, action](const ii::json::Object& args, const ToolContext& context) {
                const auto id = self->sessionId(self->conversation(context.sessionId), context.cancellation);
                ii::json::Object result;
                if (action == "enqueue") result = self->options.engine->enqueueInput(id, args, context.cancellation);
                else if (action == "remove") result = self->options.engine->removeInput(id, args["input_id"].text(), context.cancellation);
                else result = self->options.engine->queuedInputs(id, args["offset"].int32(), args["limit"].int32(32), context.cancellation);
                return ToolResult{std::string(ii::json::serialize(result)), result};
            };
            frozen->add(std::move(control));
        }
        frozen->add(std::move(run)); frozen->add(std::move(compact));
        Tool session;
        session.definition = {"iiLocalLLM.agent.session", "Inspect only this MCP connection's local agent conversation.",
            {{"type", "object"}, {"additionalProperties", false}, {"properties", ii::json::Object{{"include_messages", ii::json::Object{{"type", "boolean"}}}}}}, {}, true, true};
        session.definition.metadata={{"source","builtin.agent.control"}};
        session.execute = [self](const ii::json::Object& args, const ToolContext& context) {
            auto conversation = self->conversation(context.sessionId);
            std::unique_lock lock(conversation->mutex, std::defer_lock); acquire(lock, context.cancellation);
            const auto id = self->sessionId(conversation, context.cancellation, false);
            ii::json::Object value{{"session_id", id}, {"model", self->options.model}, {"message_count", 0}};
            if (!id.empty()) {
                const auto session = self->options.engine->session(id);
                value["working_directory"]=session.workingDirectory;value["message_count"] = session.messages.size(); value["compaction_count"] = session.compactions.size();
                if (!session.compactions.empty()) value["compaction"] = toJson(session.compactions.back());
                if (args["include_messages"].flag()) { ii::json::Array messages; for (const auto& m : session.messages) messages.push_back(toJson(m)); value["messages"] = messages; }
            }
            return ToolResult{std::string(ii::json::serialize(value)), value};
        };
        frozen->add(std::move(session)); return frozen;
    }
    ii::json::Object call(const ii::json::Object& params, const mcp::ServerRequestContext& request) {
        auto frozen = snapshot(); const auto name = params["name"].text();
        try { frozen->get(name); } catch (const Error& e) {
            if (e.code() == ErrorCode::NotFound) throw mcp::RpcError(-32602, "Unknown MCP tool: " + name);
            throw;
        }
        auto runnerOptions=options.tools;
        if(options.engine){runnerOptions.hookModel=options.engine->hookModel();runnerOptions.hookModelName=options.model;runnerOptions.hookAgent=options.engine->hookAgent();runnerOptions.planning=options.engine->planning();}
        if(options.permissionRequests)runnerOptions.permissionRequests=conversation(request.sessionId)->permissionRequests;
        ToolRunner runner(frozen, policy, runnerOptions);
        ToolCall call{uuid(), name, params["arguments"].object()};
        ToolContext context{request.sessionId, uuid(), options.workingDirectory, {}, request.cancellation, request.progress};
        context.permissionRequests=runnerOptions.permissionRequests;
        if(!options.engine&&!options.tools.hooks.empty()) {
            context.asyncHooks=conversation(request.sessionId)->hooks;context.hookCancellation=request.cancellation;
        }
        // Hooks, nested runs and tool progress all share one MCP request token.
        // Serialize their notifications with a monotonic bridge step counter.
        if(request.progress) {
            struct Progress {std::mutex mutex;std::uint64_t step=0;};auto state=std::make_shared<Progress>();
            context.progress=[state,send=request.progress](ii::json::Object data) {
                std::lock_guard lock(state->mutex);auto metadata=data["_meta"].object();
                metadata["iisacc/sourceProgress"]=ii::json::Object{{"progress",data.field("progress")},{"total",data.field("total")}};
                data["_meta"]=metadata;data["progress"]=double(++state->step);data.erase("total");send(data);
            };
        }
        std::unique_ptr<Invocation> invocation;
        if(options.engine&&name!="iiLocalLLM.agent.clear") {
            invocation=std::make_unique<Invocation>(conversation(request.sessionId),context.runId,request.cancellation);
            context.cancellation=invocation->token;
        }
        if (!options.artifactsDirectory.empty()) context.artifactsDirectory = iiFileProvider::fsio::PathInfo(options.artifactsDirectory).join(context.sessionId + '/' + context.runId);
        const auto source = frozen->get(name).definition.metadata["source"].text();
        if(options.engine&&!detail::decisionControl(frozen->get(name).definition))options.engine->bindDecisionContext(context,sessionId(conversation(request.sessionId),context.cancellation));
        std::shared_ptr<void> workspaceScope;
        auto bindContext = [&](bool history=false) {
            const bool native=source=="builtin.workspace"||source=="builtin.shell"||source=="builtin.shell.control"||source=="builtin.plan"||source=="builtin.user-question"||source=="builtin.memory"||source=="builtin.session-history"||source=="builtin.web"||source=="builtin.lsp"||source=="builtin.lsp.control"||source=="builtin.worktree"||source=="builtin.worktree.control";
            if(options.engine&&(native||!options.tools.hooks.empty()||options.engine->planning())) {
                const auto owner=sessionId(conversation(request.sessionId),context.cancellation);
                context.planningSessionId=owner;
                // MCP task/control wrappers still need the connection ID to
                // resolve their owner. Hooks get that actual owner's snapshot.
                if(native)context.sessionId=owner;
                context.transcriptPath=options.engine->transcriptPath(owner);
                if(source=="builtin.web")context.sessionSnapshot=std::make_shared<Session>(options.engine->sessionMetadata(owner));
                if(!options.tools.hooks.empty()) {
                    context.asyncHooks=options.engine->hookScope(owner);context.hookCancellation=context.cancellation;
                    if(history)try {context.sessionSnapshot=std::make_shared<Session>(options.engine->session(owner));}
                        catch(const Error& error){if(error.code()!=ErrorCode::ModelInUse)throw;}
                    if(!context.sessionSnapshot)context.sessionSnapshot=std::make_shared<Session>(options.engine->sessionMetadata(owner));
                }
                if(native)workspaceScope=options.engine->bindWorkspaceContext(context,source=="builtin.workspace");
            }
        };
        int hookProgress=0;
        auto observe=[&](const Event& event) {
            if((event.kind==EventKind::Procedure||event.kind==EventKind::Hook||event.kind==EventKind::PermissionRequested||event.kind==EventKind::PermissionResolved)&&context.progress)context.progress({{"progress",++hookProgress},{"message",enumName(event.kind)},
                {"_meta",ii::json::Object{{"iisacc/agentEvent",toJson(event)}}}});
        };
        const bool shellControl = source == "builtin.shell.control" && std::set<std::string>{"TaskOutput", "TaskStop", "ShellTaskList"}.contains(name);
        const bool inputControl = options.engine && source == "builtin.input.control"
            && std::set<std::string>{"iiLocalLLM.agent.inputs.enqueue", "iiLocalLLM.agent.inputs.list", "iiLocalLLM.agent.inputs.remove"}.contains(name);
        const bool subagentControl = options.engine && source == "builtin.subagent.control";
        const bool teamControl=options.engine&&source=="builtin.team.control";
        const bool sessionControl=options.engine&&((source=="builtin.session.control"&&name=="iiLocalLLM.agent.clear")
            ||(source=="builtin.session.fork"&&name=="iiLocalLLM.agent.fork"));
        const bool planControl=options.engine&&(source=="builtin.plan.control"||source=="builtin.plan");
        const bool memoryControl=options.engine&&(source=="builtin.memory.control"||source=="builtin.checkpoint.control");
        // Questions and web extraction do not mutate the application workspace.
        // Holding the registry lock while waiting on a person/network/model
        // would block independent app actions. WebFetch owns its own admission.
        const bool userQuestion = source == "builtin.user-question" && name == "AskUserQuestion";
        const bool webFetch = source == "builtin.web" && name == "WebFetch";
        const bool lsp = source=="builtin.lsp"||source=="builtin.lsp.control";
        const bool worktree = source=="builtin.worktree"||source=="builtin.worktree.control";
        if (shellControl || inputControl || subagentControl || teamControl || sessionControl || planControl || userQuestion || webFetch || lsp || worktree || memoryControl) { bindContext(userQuestion||webFetch||lsp||worktree); return wireResult(runner.run(call, context,observe)); }
        std::shared_lock shared(execution, std::defer_lock); std::unique_lock exclusive(execution, std::defer_lock);
        if (runner.concurrencySafe(call)) acquire(shared, context.cancellation); else acquire(exclusive, context.cancellation);
        bindContext(true);
        return wireResult(runner.run(call, context,observe));
    }
};
}
mcp::ServerOptions mcpServerOptions(std::shared_ptr<ToolRegistry> registry,
    std::shared_ptr<const PermissionPolicy> policy, McpServerOptions options) {
    auto state = std::make_shared<Bridge>(std::move(registry), std::move(policy), std::move(options));
    state->snapshot(); // Validate reserved names and agent schemas before publishing.
    mcp::ServerOptions server;
    server.lists["tools/list"] = [state](const auto&) {
        ii::json::Array result;
        const auto snapshot=state->snapshot();
        for (const auto& tool : snapshot->definitions()) {
            auto definition=wireDefinition(tool,state->options.appId);auto metadata=definition["_meta"].object();
            // Imported observations can be rewritten after their original schema
            // check. Do not promise that server's structured result on re-export.
            if(!state->options.tools.hooks.empty()&&snapshot->get(tool.name).isMcp)definition.erase("outputSchema");
            metadata["iisacc/hooksEnabled"]=!state->options.tools.hooks.empty();definition["_meta"]=metadata;result.push_back(definition);
        }
        return result;
    };
    server.handlers["tools/call"] = [state](const auto& params, const auto& request) { return state->call(params, request); };
    if(state->options.engine&&state->options.engine->teamsEnabled()){
        server.experimentalCapabilities["iisacc/teams"]=ii::json::Object{{"schema","iisacc.teams/1"},{"scope","connection-conversation"},
            {"statusMethod","iisacc/teams/status"},{"inboxMethod","iisacc/teams/inbox"},{"sendMethod","iisacc/teams/send"},{"stopMethod","iisacc/teams/stop"}};
        for(const auto& action:std::vector<std::string>{"status","inbox","send","stop"})server.controlHandlers["iisacc/teams/"+action]=[state,action](ii::json::Object args,const mcp::ServerRequestContext& request){
            const auto metadata=agent_text::extract(args,"_meta");ii::json::Object parameters{{"name","iiLocalLLM.agent.teams."+action},{"arguments",args}};
            if(!metadata.missing())parameters["_meta"]=metadata;
            return state->call(parameters,request);
        };
    }
    std::set<std::string> notebookTools;
    for(const auto& tool:state->registry->definitions())if(tool.metadata["source"]=="builtin.workspace")notebookTools.insert(tool.name);
    if(notebookTools.contains("Read")&&notebookTools.contains("NotebookEdit"))
        server.experimentalCapabilities["iisacc/notebooks"]=ii::json::Object{{"schema","iisacc.notebooks/1"},{"readTool","Read"},{"editTool","NotebookEdit"},{"readFormat","utf8-json"},{"nbformat",4},{"maxBytes",1024*1024}};
    if(state->options.engine&&state->options.engine->worktreesEnabled())
        server.experimentalCapabilities["iisacc/worktrees"]=ii::json::Object{{"schema","iisacc.worktrees/1"},{"enterTool","EnterWorktree"},{"exitTool","ExitWorktree"},{"statusTool","iiLocalLLM.agent.worktrees.status"},{"scope","connection-owner"}};
    if(state->options.engine&&state->options.engine->fileCheckpointsEnabled())
        server.experimentalCapabilities["iisacc/fileCheckpoints"]=ii::json::Object{{"schema","iisacc.file-checkpoints/1"},{"listTool","iiLocalLLM.agent.checkpoints.list"},{"createTool","iiLocalLLM.agent.checkpoints.create"},{"rewindTool","iiLocalLLM.agent.checkpoints.rewind"},{"scope","connection-owner"}};
    if(state->options.engine)server.experimentalCapabilities["iisacc/sessionFork"]=ii::json::Object{{"schema","iisacc.session-fork/1"},{"tool","iiLocalLLM.agent.fork"},{"switchesConversation",true},{"scope","connection-owner"}};
    if(state->options.engine&&state->options.engine->lspTool())
        server.experimentalCapabilities["iisacc/lsp"]=ii::json::Object{{"schema","iisacc.lsp/1"},{"tool","LSP"},{"statusTool","iiLocalLLM.agent.lsp.status"},{"positionEncoding","utf-16"}};
    if(state->options.engine&&state->options.engine->webFetchTool())
        server.experimentalCapabilities["iisacc/webFetch"]=ii::json::Object{{"schema","iisacc.web-fetch/1"},{"tool","WebFetch"},{"domainPermission",true},{"localModel",true}};
    if(state->options.engine&&state->options.engine->sessionSearchTool())
        server.experimentalCapabilities["iisacc/sessionHistory"]=ii::json::Object{{"schema","iisacc.session-history/1"},{"searchTool","SessionSearch"},
            {"scope","host-workspace"},{"cursorScope","connection-conversation"},{"pagination","single-use-cursor"},{"matching","case-insensitive-literal"}};
    if(state->options.engine&&state->options.engine->projectMemoryEnabled())
        server.experimentalCapabilities["iisacc/projectMemory"]=ii::json::Object{{"schema","iisacc.project-memory/1"},
            {"getTool","iiLocalLLM.agent.memory.get"},{"forgetTool","MemoryForget"},{"scope","host-workspace"},
            {"fileTools",ii::json::Array{"Read","Write","Edit","Glob","Grep"}},
            {"recallTool",state->options.engine->memoryRecallEnabled()?ii::json::Item("iiLocalLLM.agent.memory.recall"):ii::json::Item(nullptr)},
            {"extractionTools",state->options.engine->memoryExtractionEnabled()?ii::json::Array{"iiLocalLLM.agent.memory.extract","iiLocalLLM.agent.memory.extraction.status","iiLocalLLM.agent.memory.extraction.cancel"}:ii::json::Array{}}};
    if(state->options.engine&&state->options.engine->memoryExtractionEnabled()) {
        auto capability=server.experimentalCapabilities["iisacc/projectMemory"].object();
        capability["extractionStatusMethod"]="iisacc/memory/extraction/status";capability["extractionCancelMethod"]="iisacc/memory/extraction/cancel";
        server.experimentalCapabilities["iisacc/projectMemory"]=capability;
        for(const auto& method:std::vector<std::string>{"iisacc/memory/extraction/status","iisacc/memory/extraction/cancel"})
            server.controlHandlers[method]=[state,method](const ii::json::Object& params,const mcp::ServerRequestContext& request) {
                request.cancellation.throwIfCancelled();const bool cancel=method.ends_with("/cancel");
                const std::vector<std::string> keys=cancel?std::vector<std::string>{"_meta"}:std::vector<std::string>{"offset","limit","_meta"};
                for(auto it=params.begin();it!=params.end();++it)if(!std::ranges::contains(keys, it->first))throw mcp::RpcError(-32602,"Unknown memory extraction control parameter");
                auto integer=[&](const std::string& key,int fallback,int maximum) {
                    const auto value=params.field(key);const auto number=value.number(fallback);
                    if(!value.missing()&&(!value.is_number()||number<(key=="limit"?1:0)||number>maximum||std::floor(number)!=number))
                        throw mcp::RpcError(-32602,"Invalid memory extraction status page");return int(number);
                };
                const auto owner=state->sessionId(state->conversation(request.sessionId),request.cancellation);
                return cancel?state->options.engine->cancelMemoryExtraction(owner):state->options.engine->memoryExtractionStatus(owner,integer("offset",0,4096),integer("limit",32,32));
            };
    }
    if(state->options.engine&&state->options.engine->memoryDreamAvailable()) {
        server.experimentalCapabilities["iisacc/memoryDream"]=ii::json::Object{{"schema","iisacc.memory-dream/1"},
            {"automatic",state->options.engine->automaticMemoryDream()},{"requestTool","iiLocalLLM.agent.memory.dream"},
            {"statusTool","iiLocalLLM.agent.memory.dream.status"},{"cancelTool","iiLocalLLM.agent.memory.dream.cancel"},
            {"statusMethod","iisacc/memory/dream/status"},{"cancelMethod","iisacc/memory/dream/cancel"}};
        for(const auto& method:std::vector<std::string>{"iisacc/memory/dream/status","iisacc/memory/dream/cancel"})
            server.controlHandlers[method]=[state,method](const ii::json::Object& params,const mcp::ServerRequestContext& request) {
                request.cancellation.throwIfCancelled();const bool cancel=method.ends_with("/cancel");
                const std::vector<std::string> keys=cancel?std::vector<std::string>{"_meta"}:std::vector<std::string>{"offset","limit","_meta"};
                for(auto it=params.begin();it!=params.end();++it)if(!std::ranges::contains(keys, it->first))throw mcp::RpcError(-32602,"Unknown memory consolidation control parameter");
                auto integer=[&](const std::string& key,int fallback,int maximum) {
                    const auto value=params.field(key);const auto number=value.number(fallback);
                    if(!value.missing()&&(!value.is_number()||number<(key=="limit"?1:0)||number>maximum||std::floor(number)!=number))
                        throw mcp::RpcError(-32602,"Invalid memory consolidation status page");return int(number);
                };
                const auto owner=state->sessionId(state->conversation(request.sessionId),request.cancellation);
                return cancel?state->options.engine->cancelMemoryDream(owner):state->options.engine->memoryDreamStatus(owner,integer("offset",0,4096),integer("limit",8,8));
            };
    }
    if(state->options.engine&&state->options.engine->userQuestionTool()) {
        const auto definition=state->options.engine->userQuestionTool()->definition;
        server.experimentalCapabilities["iisacc/userQuestions"]=ii::json::Object{{"schema","iisacc.user-question/1"},
            {"tool","AskUserQuestion"},{"permissionRequests",bool(state->options.permissionRequests)},
            {"responseField","updatedInput"},{"previewFormat",definition.metadata["preview_format"]}};
    }
    if(state->options.engine&&state->options.engine->planning()) {
        server.experimentalCapabilities["iisacc/planMode"]=ii::json::Object{{"schema","iisacc.plan/1"},
            {"statusMethod","iisacc/plan/status"},{"enterTool","EnterPlanMode"},{"exitTool","ExitPlanMode"}};
        server.controlHandlers["iisacc/plan/status"]=[state](const ii::json::Object& params,const mcp::ServerRequestContext& request) {
            for(auto i=params.begin();i!=params.end();++i)if(i->first!="_meta")throw mcp::RpcError(-32602,"Unknown plan status parameter: "+i->first);
            return state->options.engine->planStatus(state->sessionId(state->conversation(request.sessionId),request.cancellation),request.cancellation);
        };
    }
    if(state->options.engine||!state->options.tools.hooks.empty()) {
        server.experimentalCapabilities["iisacc/asyncHooks"]=ii::json::Object{{"schema","iisacc.async-hooks/1"},
            {"statusMethod","iisacc/hooks/status"},{"cancelMethod","iisacc/hooks/cancel"}};
        for(const auto& method:std::vector<std::string>{"iisacc/hooks/status","iisacc/hooks/cancel"})
            server.controlHandlers[method]=[state,method](const ii::json::Object& params,const mcp::ServerRequestContext& request) {
                request.cancellation.throwIfCancelled();const bool cancel=method.ends_with("/cancel");
                const std::vector<std::string> keys=cancel?std::vector<std::string>{"hook_id","_meta"}:std::vector<std::string>{"offset","limit","_meta"};
                for(auto i=params.begin();i!=params.end();++i)if(!std::ranges::contains(keys, i->first))throw mcp::RpcError(-32602,"Unknown hook control parameter: "+i->first);
                if(cancel&&params.contains("hook_id")&&(!params["hook_id"].is_text()||params["hook_id"].text().empty()||params["hook_id"].text().size()>128))
                    throw mcp::RpcError(-32602,"Invalid hook_id");
                auto integer=[&](const std::string& key,int fallback,int minimum,int maximum) {
                    const auto value=params.field(key);const auto number=value.number(fallback);
                    if(!value.missing()&&(!value.is_number()||number<minimum||number>maximum||std::floor(number)!=number))throw mcp::RpcError(-32602,"Invalid hook page");
                    return int(number);
                };
                const auto offset=integer("offset",0,0,1000000),limit=integer("limit",32,1,128);
                if(!state->options.engine) {
                    const auto scope=state->conversation(request.sessionId)->hooks;
                    if(cancel)return ii::json::Object{{"session_id",request.sessionId},{"cancelled_hooks",scope->cancel(params["hook_id"].text())},{"wake_run_cancel_requested",false}};
                    const auto records=scope->status();ii::json::Array page;
                    for(std::ptrdiff_t i=offset;i<records.size()&&i<std::ptrdiff_t(offset)+limit;++i)page.push_back(records[i]);
                    ii::json::Object result{{"session_id",request.sessionId},{"hooks",page},{"count",records.size()},{"max_wake_runs",0},{"wake_disabled",true}};
                    if(std::ptrdiff_t(offset)+limit<records.size())result["next_offset"]=offset+limit;
                    return result;
                }
                const auto owner=state->sessionId(state->conversation(request.sessionId),request.cancellation);
                return cancel?state->options.engine->cancelHooks(owner,params["hook_id"].text()):state->options.engine->hookStatus(owner,offset,limit);
            };
    }
    if(state->options.engine) {
        server.experimentalCapabilities["iisacc/procedures"]=ii::json::Object{{"schema","iisacc.procedure/1"},{"listMethod","iisacc/procedures/list"},{"respondMethod","iisacc/procedures/respond"}};
        for(const auto& method:std::vector<std::string>{"iisacc/procedures/list","iisacc/procedures/respond"})server.controlHandlers[method]=[state,method](const ii::json::Object& params,const mcp::ServerRequestContext& request){
            request.cancellation.throwIfCancelled();const bool listing=method.ends_with("/list");
            const std::vector<std::string> keys=listing?std::vector<std::string>{"after","limit","_meta"}:std::vector<std::string>{"procedure_id","response","_meta"};
            for(auto it=params.begin();it!=params.end();++it)if(!std::ranges::contains(keys, it->first))throw mcp::RpcError(-32602,"Unknown procedure parameter: "+it->first);
            const auto owner=state->sessionId(state->conversation(request.sessionId),request.cancellation);
            if(!listing){if(!params["procedure_id"].is_text()||!params["response"].is_object())throw mcp::RpcError(-32602,"procedure_id and response are required");
                return state->options.engine->respondProcedure(params["procedure_id"].text(),params["response"].object(),owner);}
            const auto cursor=params.field("after"),limit=params.field("limit");const auto after=cursor.number(),count=limit.number(128);
            if((!cursor.missing()&&(!cursor.is_number()||after<0||after>9007199254740991.0||std::floor(after)!=after))
                ||(!limit.missing()&&(!limit.is_number()||count<1||count>128||std::floor(count)!=count)))throw mcp::RpcError(-32602,"Invalid procedure cursor or limit");
            return state->options.engine->procedures(owner,std::int64_t(after),int(count));
        };
    }
    if(state->options.permissionRequests) {
        server.experimentalCapabilities["iisacc/permissionRequests"]=ii::json::Object{{"schema","iisacc.permission-request/1"},
            {"pendingMethod","iisacc/permissions/pending"},{"respondMethod","iisacc/permissions/respond"}};
        for(const auto& method:std::vector<std::string>{"iisacc/permissions/pending","iisacc/permissions/respond"})
            server.controlHandlers[method]=[state,method](const ii::json::Object& params,const mcp::ServerRequestContext& request) {
                request.cancellation.throwIfCancelled();const bool pending=method.ends_with("/pending");
                const std::vector<std::string> keys=pending?std::vector<std::string>{"after","limit","_meta"}:std::vector<std::string>{"request_id","decision","_meta"};
                for(auto i=params.begin();i!=params.end();++i)if(!std::ranges::contains(keys, i->first))throw mcp::RpcError(-32602,"Unknown permission parameter: "+i->first);
                auto broker=state->conversation(request.sessionId)->permissionRequests;
                if(!pending) {
                    if(!params["request_id"].is_text()||!params["decision"].is_object())throw mcp::RpcError(-32602,"Permission request_id and decision are required");
                    return broker->respond(params["request_id"].text(),params["decision"].object());
                }
                const auto after=params.field("after");const auto cursor=after.number();const auto limit=params.field("limit");const auto count=limit.number(32);
                if((!after.missing()&&(!after.is_number()||cursor<0||cursor>9007199254740991.0||std::floor(cursor)!=cursor))
                    ||(!limit.missing()&&(!limit.is_number()||count<1||count>128||std::floor(count)!=count)))throw mcp::RpcError(-32602,"Invalid permission page");
                // Leave room for the JSON-RPC envelope in the default 8 MiB frame.
                return broker->pending(std::int64_t(cursor),int(count),5*1024*1024);
            };
    }
    server.onClosed = [state](const std::string& session) { state->closeConnection(session); };
    return server;
}
}
