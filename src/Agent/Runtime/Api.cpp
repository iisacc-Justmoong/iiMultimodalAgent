#include <AgentWorkers.h>
#include <iiFileProviderCompatibility.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/McpConnections.h>
#include <iiMultimodalAgent/Inference.h>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <condition_variable>

namespace iiMultimodalAgent::agent {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
std::string uuid() { return iiLocalLLM::detail::requestId(); }
void require(bool ok, std::string message, ErrorCode code = ErrorCode::InvalidArgument) { if (!ok) throw Error(code, message); }
void fields(const ii::json::Object& p, const std::set<std::string>& allowed) {
    for (auto it = p.begin(); it != p.end(); ++it) require(allowed.contains(it->first), "Unknown agent API parameter: " + it->first);
}
std::string text(const ii::json::Object& p, const std::string& key, bool required = true) {
    const auto value = p.field(key);
    require((!required && value.missing()) || (value.is_text() && (!required || !ii::core::trim_ascii(value.text()).empty())), "Invalid agent API " + key);
    return value.text();
}
int integer(const ii::json::Object& p, const std::string& key, int fallback, int minimum, int maximum) {
    const auto value = p.field(key); if (value.missing()) return fallback;
    require(value.is_number() && value.number() >= minimum && value.number() <= maximum
        && value.number() == value.int32(), "Invalid agent API " + key); return value.int32();
}
ii::json::Object object(const ii::json::Object& p, const std::string& key) {
    const auto value = p.field(key); require(value.missing() || value.is_object(), "Invalid agent API " + key); return value.object();
}
std::vector<std::string> contextPaths(const ii::json::Object& parameters, int limit) {
    const auto value = parameters.field("context_paths");
    require(value.missing() || (value.is_array() && value.array().size() <= limit), "Invalid agent API context_paths");
    std::vector<std::string> paths;
    for (const auto& item : value.array()) {
        require(item.is_text() && !item.text().empty() && item.text().size() <= 4096, "Invalid agent API context path");
        paths.push_back(item.text());
    }
    return paths;
}
std::vector<std::string> methods() { return {"agent.info", "agent.plugins.list", "agent.sessions.create", "agent.sessions.list", "agent.sessions.get",
    "agent.sessions.fork", "agent.sessions.compact", "agent.context.get", "agent.skills.list", "agent.permissions.get", "agent.mcp.status", "agent.run", "agent.cancel", "agent.status",
    "agent.tasks.create", "agent.tasks.get", "agent.tasks.list", "agent.tasks.update", "agent.tasks.claim", "agent.todos.write", "agent.todos.get",
    "agent.shell.start", "agent.shell.output", "agent.shell.stop", "agent.shell.list",
    "agent.agents.run", "agent.agents.output", "agent.agents.stop", "agent.agents.list", "agent.agents.profiles",
    "agent.teams.create", "agent.teams.delete", "agent.teams.status", "agent.teams.inbox", "agent.teams.send", "agent.teams.spawn", "agent.teams.wait", "agent.teams.stop",
    "agent.inputs.enqueue", "agent.inputs.list", "agent.inputs.remove", "agent.inputs.run", "agent.sessions.end", "agent.sessions.clear",
    "agent.permissions.pending", "agent.permissions.respond", "agent.procedures.list", "agent.procedures.respond", "agent.hooks.status", "agent.hooks.cancel",
    "agent.plan.get", "agent.plan.enter", "agent.plan.exit", "agent.questions.ask",
    "agent.memory.get", "agent.memory.read", "agent.memory.write", "agent.memory.edit", "agent.memory.glob", "agent.memory.grep", "agent.memory.forget", "agent.memory.recall",
    "agent.memory.extract", "agent.memory.extraction.status", "agent.memory.extraction.cancel", "agent.sessions.search",
    "agent.memory.dream", "agent.memory.dream.status", "agent.memory.dream.cancel", "agent.web.fetch", "agent.graphql.execute", "agent.lsp.query", "agent.lsp.status", "agent.worktrees.status", "agent.worktrees.enter", "agent.worktrees.exit", "agent.notebooks.read", "agent.notebooks.edit",
    "agent.checkpoints.list", "agent.checkpoints.create", "agent.checkpoints.rewind"}; }
bool dreamControl(const std::string& method){return method=="agent.memory.dream.status"||method=="agent.memory.dream.cancel";}
bool extractionControl(const std::string& method){return method=="agent.memory.extraction.status"||method=="agent.memory.extraction.cancel";}
bool hookControl(const std::string& method) {return method=="agent.hooks.status"||method=="agent.hooks.cancel";}
bool teamControl(const std::string& method){return method=="agent.teams.status"||method=="agent.teams.inbox"||method=="agent.teams.send"||method=="agent.teams.stop";}
bool inputControl(const std::string& method) {
    return method == "agent.inputs.enqueue" || method == "agent.inputs.list" || method == "agent.inputs.remove" || method=="agent.plan.get";
}
ii::json::Object sessionObject(const Session& s, int offset = 0, int limit = 0) {
    require(offset <= s.messages.size(), "Message offset exceeds the session length");
    ii::json::Array messages;
    const auto end = std::min<std::ptrdiff_t>(s.messages.size(), std::ptrdiff_t(offset) + limit);
    for (auto n = offset; n < end; ++n) messages.push_back(toJson(s.messages[n]));
    ii::json::Object value{{"session_id", s.id}, {"model", s.model}, {"system", s.systemPrompt},
        {"working_directory", s.workingDirectory}, {"message_count", s.messages.size()}, {"messages", messages}};
    value["compaction_count"] = s.compactions.size();
    if(!s.parentSessionId.empty())value["parent_session_id"]=s.parentSessionId;
    if (!s.compactions.empty()) value["compaction"] = toJson(s.compactions.back());
    if (end < s.messages.size()) value["next_offset"] = end;
    return value;
}
bool nested(const std::string& path, const std::string& root) { return path == root || path.starts_with(root.ends_with('/') ? root : root + '/'); }
}
class Api::Impl : public std::enable_shared_from_this<Impl> {
public:
    struct Client { std::string id; std::string digest; std::shared_ptr<Engine> engine; std::shared_ptr<Subagents> subagents; std::shared_ptr<Teams> teams; std::mutex creation; std::set<std::string> ending; int reservedSessions=0; std::shared_ptr<PermissionRequests> permissionRequests; };
    struct Job {
        std::string id, method, clientId; ii::json::Object params; CancellationToken token;
        Clock::time_point deadline; std::atomic_bool running = false;
        bool inputControl = false;
        std::shared_ptr<std::promise<ii::json::Item>> promise;
    };
    ApiOptions options;
    std::mutex mutex, joining;
    std::condition_variable changed;
    bool stopping = false;
    std::map<std::string, std::shared_ptr<Client>> clients;
    std::map<std::string, std::shared_ptr<Job>> active;
    work::Workers workers, inputWorkers;
    std::unique_ptr<iiFileProvider::native::FileLease> stateLock;

    Impl(std::shared_ptr<Model> model, std::shared_ptr<ToolRegistry> registry,
        std::shared_ptr<const PermissionPolicy> policy, ApiOptions o) : options(std::move(o)) {
        require(model && registry && policy && !options.clientTokens.empty() && options.clientTokens.size() <= 64
            && options.engine.sessionsDirectory.empty() && options.maxConcurrentRequests >= 1 && options.maxConcurrentRequests <= 64
            && options.maxQueuedRequests >= 0 && options.maxQueuedRequests <= 10000
            && options.maxSessionsPerClient >= 1 && options.maxTurns >= 1 && options.maxTurns <= 10000
            && options.maxResultBytes >= 1024 && options.requestTimeoutMs > 0
            && options.maxConcurrentInputControls >= 1 && options.maxConcurrentInputControls <= 16
            && options.maxQueuedInputControls >= 0 && options.maxQueuedInputControls <= 10000, "Invalid agent API configuration");
        require(!options.engine.permissionRequests,"Agent API assigns private permission channels; configure ApiOptions.permissionRequests");
        require(!options.engine.procedures&&options.engine.procedureOwnerSessionId.empty()&&options.engine.parentProcedureId.empty()&&options.engine.procedureAgentId.empty(),
            "Agent API assigns private procedure channels and lineage; configure ApiOptions.procedures");
        require(options.engine.projectMemory.directory.empty(),"Agent API assigns private project memory per client");
        require(!options.engine.memoryDream.automatic||(options.engine.projectMemoryEnabled&&options.engine.sessionHistoryEnabled),
            "Automatic memory consolidation requires project memory and session history");
        if(options.permissionRequests) {
            PermissionRequests validate(*options.permissionRequests);
            require(options.permissionRequests->maxRequestBytes<=options.maxResultBytes-256,"Permission requests must fit the API result limit");
        }
        options.workingDirectory = iiFileProvider::fsio::PathInfo(options.workingDirectory).canonical();
        require(!options.workingDirectory.empty() && !iiFileProvider::fsio::PathInfo(options.workingDirectory).root() && iiFileProvider::fsio::PathInfo(options.workingDirectory).directory(), "Agent API workspace must exist");
        require(options.engine.projectContext.rootDirectory.empty()
            || iiFileProvider::fsio::PathInfo(options.engine.projectContext.rootDirectory).canonical() == options.workingDirectory,
            "Agent API instruction root must equal its workspace");
        options.engine.projectContext.rootDirectory = options.workingDirectory;
        require(!ii::core::trim_ascii(options.stateDirectory).empty() && iiFileProvider::fsio::ensureDirectory(options.stateDirectory), "Cannot create agent API state directory");
        options.stateDirectory = iiFileProvider::fsio::PathInfo(options.stateDirectory).canonical();
        require(!nested(options.stateDirectory, options.workingDirectory) && !nested(options.workingDirectory, options.stateDirectory),
            "Agent API state and tool workspace must be disjoint");
        require(iiFileProvider::fsio::setMode(options.stateDirectory, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec),
            "Cannot make agent API state private", ErrorCode::StorageFailure);
        stateLock = std::make_unique<iiFileProvider::native::FileLease>(iiFileProvider::fsio::PathInfo(options.stateDirectory).join("api.lock")); require(stateLock->acquire(), "Agent API state is already owned or inaccessible", ErrorCode::AlreadyExists);
        const agent_text::Pattern idPattern("^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$"), tokenPattern("^[A-Za-z0-9_-]{32,256}$");
        std::set<std::string> digests;
        for (auto it = options.clientTokens.begin(); it != options.clientTokens.end(); ++it) {
            require(idPattern.search(it->first).matched() && tokenPattern.search(it->second).matched(), "Invalid agent API client ID or token format");
            auto client = std::make_shared<Client>(); client->id = it->first;
            client->digest = ii::core::decode_hex(iiFileProvider::native::sha256(it->second)).value();
            require(!digests.contains(client->digest), "Agent API tokens must be distinct"); digests.insert(client->digest);
            auto engineOptions = options.engine;
            auto procedureOptions=options.procedures;procedureOptions.maxRecordBytes=std::min(procedureOptions.maxRecordBytes,options.maxResultBytes);
            engineOptions.procedures=std::make_shared<Procedures>(procedureOptions);
            if(options.permissionRequests) {
                client->permissionRequests=std::make_shared<PermissionRequests>(*options.permissionRequests);
                engineOptions.permissionRequests=client->permissionRequests;
            }
            const auto directory = std::string(iiFileProvider::native::sha256(client->id));
            engineOptions.sessionsDirectory = iiFileProvider::fsio::PathInfo(options.stateDirectory).join(directory + "/sessions");
            if (engineOptions.multimodal.image || engineOptions.multimodal.audio || engineOptions.multimodal.speech) {
                const auto generated = iiFileProvider::fsio::PathInfo(options.stateDirectory).join(directory + "/generated");
                require(iiFileProvider::fsio::ensureDirectory(generated), "Cannot create private generated media directory", ErrorCode::StorageFailure);
                engineOptions.multimodal.outputDirectory = iiFileProvider::fsio::path(generated);
            }
            if (options.subagentsEnabled) {
                require(options.subagents.workingDirectory.empty() && options.subagents.stateDirectory.empty(), "Agent API assigns subagent workspace and state");
                auto so = options.subagents; so.workingDirectory = options.workingDirectory;
                so.stateDirectory = iiFileProvider::fsio::PathInfo(options.stateDirectory).join(directory + "/subagents");
                client->subagents = std::make_shared<Subagents>(model, registry, policy, engineOptions, so);
                Subagents::attach(engineOptions,client->subagents);
            }
            if(options.teamsEnabled){
                require(options.teams.workingDirectory.empty(),"Agent API assigns team workspace and state");
                auto config=options.teams;config.workingDirectory=options.workingDirectory;
                client->teams=std::make_shared<Teams>(model,registry,policy,engineOptions,config);
                Teams::attach(engineOptions,client->teams);
            }
            client->engine = std::make_shared<Engine>(model, registry, policy, engineOptions);
            clients.emplace(client->id, std::move(client));
        }
        options.clientTokens.clear(); workers.emplace(work::limits(options.maxConcurrentRequests,options.maxQueuedRequests));
        inputWorkers.emplace(work::limits(options.maxConcurrentInputControls,options.maxQueuedInputControls));
    }
    std::shared_ptr<Client> authenticateLocked(const std::string& credential) {
        require(!stopping, "Agent API is shutting down", ErrorCode::ShuttingDown);
        const auto digest = ii::core::decode_hex(iiFileProvider::native::sha256(credential)).value();
        std::shared_ptr<Client> found;
        for (const auto& [id, client] : clients) {
            unsigned difference = 0;
            for (std::ptrdiff_t n = 0; n < digest.size(); ++n) difference |= unsigned(static_cast<unsigned char>(digest[n]) ^ static_cast<unsigned char>(client->digest[n]));
            if (!difference) found = client;
        }
        require(bool(found), "Agent API credential is missing or invalid", ErrorCode::Unauthorized); return found;
    }
    Session session(const std::shared_ptr<Client>& client, const ii::json::Object& p) {
        auto result = client->engine->session(text(p, "session_id"));
        require(client->engine->sessionMetadata(result.id).workingDirectory == options.workingDirectory, "Session belongs to a different workspace", ErrorCode::NotFound); return result;
    }
    ii::json::Item perform(const std::shared_ptr<Client>& client, const std::shared_ptr<Job>& job, RpcEventCallback callback) {
        const auto& p = job->params; const auto& method = job->method;
        if(method=="agent.plugins.list"){fields(p,{});return client->engine->plugins();}
        if (method == "agent.info") {
            fields(p, {}); ii::json::Array names; for (const auto& name : methods()) names.push_back(name);
            return ii::json::Object{{"protocol", "iisacc.agent/1"}, {"multimodal",multimodalCapabilities(options.engine.multimodal)}, {"client_id", client->id}, {"methods", names}, {"max_turns", options.maxTurns},
                {"working_directory", options.workingDirectory}, {"project_context_enabled", options.engine.projectContext.enabled},
                {"auto_compact_enabled", options.engine.compaction.automatic}, {"tool_search_enabled", options.engine.toolSearch.enabled},
                {"task_tools_enabled", client->engine->taskToolsEnabled()}, {"plan_tools_enabled",bool(client->engine->planning())}, {"background_tasks_enabled", client->engine->backgroundTasksEnabled()},
                {"input_queue_enabled", true}, {"skills_enabled", options.engine.skills.enabled}, {"subagents_enabled", options.subagentsEnabled}, {"teams_enabled",options.teamsEnabled},
                {"team_auto_task_claim_enabled",options.teamsEnabled&&options.teams.autoClaimTasks&&options.engine.taskToolsEnabled},
                {"procedures",ii::json::Object{{"schema","iisacc.procedure/1"},{"intercept",ii::json::string_array(options.procedures.intercept)},
                    {"replaceable_kinds",ii::json::Array{"input","decision_input","model","tool","completion"}},{"timeout_ms",options.procedures.timeoutMs}}},
                {"decision",ii::json::Object{{"enabled",options.engine.decision.enabled},{"schema","iisacc.decision/1"},{"input_kind","decision_input"},{"result_kind","decision"},{"missing_input_action","defer"},{"engine","iiDecision.ExactDecisionMaker"}}},
                {"hooks_enabled",!options.engine.hooks.empty()},{"async_hook_controls_enabled",true},
                {"max_async_hook_wake_runs",options.engine.maxAsyncHookWakeRuns},{"permission_requests_enabled",bool(client->permissionRequests)},
                {"user_questions_enabled",bool(client->engine->userQuestionTool())},{"project_memory_enabled",client->engine->projectMemoryEnabled()},
                {"memory_recall_enabled",client->engine->memoryRecallEnabled()},{"memory_extraction_enabled",client->engine->memoryExtractionEnabled()},
                {"session_history_enabled",bool(client->engine->sessionSearchTool())},{"memory_dream_available",client->engine->memoryDreamAvailable()},
                {"file_checkpoints_enabled",client->engine->fileCheckpointsEnabled()},{"notebooks_enabled",client->engine->notebookToolsEnabled()},{"worktrees_enabled",client->engine->worktreesEnabled()},{"lsp_enabled",bool(client->engine->lspTool())},{"web_fetch_enabled",bool(client->engine->webFetchTool())},{"graphql_enabled",client->engine->graphQLAvailable()},{"auto_dream_enabled",client->engine->automaticMemoryDream()}};
        }
        if(method=="agent.checkpoints.list"||method=="agent.checkpoints.create"){
            fields(p,{"session_id"});const auto id=text(p,"session_id");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            return method.ends_with("list")?client->engine->fileCheckpoints(id,job->token):client->engine->checkpointFiles(id,job->token);
        }
        if(method=="agent.lsp.status"||method=="agent.worktrees.status") {
            require(p.size()==1,"LSP status accepts only session_id");
            const auto id=text(p,"session_id");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            return method=="agent.worktrees.status"?client->engine->worktreeStatus(id,job->token):client->engine->lspStatus(id,job->token);
        }
        if(method=="agent.web.fetch"||method=="agent.graphql.execute"||method=="agent.lsp.query"||method=="agent.worktrees.enter"||method=="agent.worktrees.exit"||method=="agent.notebooks.read"||method=="agent.notebooks.edit"||method=="agent.checkpoints.rewind") {
            if(method=="agent.checkpoints.rewind"){fields(p,{"session_id","message_id","dry_run"});(void)text(p,"message_id");require(!p.contains("dry_run")||p["dry_run"].is_boolean(),"dry_run must be boolean");}
            const auto id=text(p,"session_id");auto arguments=p;arguments.erase("session_id");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            auto future=std::async(std::launch::async,[client,id,arguments,job,callback,method] {
                if(method=="agent.checkpoints.rewind")return client->engine->rewindFiles(id,arguments["message_id"].text(),arguments["dry_run"].flag(),job->token,[callback](const Event& event){if(callback)callback(toJson(event));});
                if(method.starts_with("agent.notebooks."))return client->engine->runNotebookTool(id,method.ends_with("read")?"Read":"NotebookEdit",arguments,job->token,[callback](const Event& event){if(callback)callback(toJson(event));});
                if(method.starts_with("agent.worktrees."))return client->engine->runWorktreeTool(id,method.ends_with("enter")?"EnterWorktree":"ExitWorktree",arguments,job->token,[callback](const Event& event){if(callback)callback(toJson(event));});
                if(method=="agent.lsp.query")return client->engine->runLsp(id,arguments,job->token,[callback](const Event& event){if(callback)callback(toJson(event));});
                if(method=="agent.graphql.execute")return client->engine->runGraphQL(id,arguments,job->token,[callback](const Event& event){if(callback)callback(toJson(event));});
                return client->engine->runWebFetch(id,arguments,job->token,[callback](const Event& event){if(callback)callback(toJson(event));});
            });
            bool timedOut=false;while(future.wait_for(10ms)!=std::future_status::ready){timedOut|=Clock::now()>=job->deadline;if(timedOut)job->token.cancel();}
            const auto value=future.get();require(!timedOut&&Clock::now()<job->deadline,"Agent API request deadline exceeded",ErrorCode::Timeout);
            return ii::json::Object{{"text",value.text},{"result",value.data},{"is_error",value.isError}};
        }
        if(method=="agent.sessions.search") {
            const auto id=text(p,"session_id");auto arguments=p;arguments.erase("session_id");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            auto future=std::async(std::launch::async,[client,id,arguments,job,callback] {
                return client->engine->runSessionSearch(id,arguments,job->token,[callback](const Event& event){if(callback)callback(toJson(event));});
            });
            bool timedOut=false;while(future.wait_for(10ms)!=std::future_status::ready){timedOut|=Clock::now()>=job->deadline;if(timedOut)job->token.cancel();}
            const auto value=future.get();require(!timedOut&&Clock::now()<job->deadline,"Agent API request deadline exceeded",ErrorCode::Timeout);
            return ii::json::Object{{"text",value.text},{"result",value.data},{"is_error",value.isError}};
        }
        if(method=="agent.memory.dream"||dreamControl(method)) {
            if(method=="agent.memory.dream.status")fields(p,{"session_id","offset","limit"});else fields(p,{"session_id"});const auto id=text(p,"session_id");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);job->token.throwIfCancelled();
            if(method=="agent.memory.dream")return client->engine->consolidateMemory(id,job->token);
            if(method=="agent.memory.dream.cancel")return client->engine->cancelMemoryDream(id);
            return client->engine->memoryDreamStatus(id,integer(p,"offset",0,0,4096),integer(p,"limit",8,1,8));
        }
        if(method=="agent.memory.extract"||extractionControl(method)) {
            if(method=="agent.memory.extraction.status")fields(p,{"session_id","offset","limit"});else fields(p,{"session_id"});const auto id=text(p,"session_id");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            job->token.throwIfCancelled();
            if(method=="agent.memory.extract")return client->engine->extractMemory(id,job->token);
            if(method=="agent.memory.extraction.cancel")return client->engine->cancelMemoryExtraction(id);
            return client->engine->memoryExtractionStatus(id,integer(p,"offset",0,0,4096),integer(p,"limit",32,1,32));
        }
        if(method=="agent.memory.recall") {
            fields(p,{"session_id","query"});const auto id=text(p,"session_id"),query=text(p,"query");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            auto future=std::async(std::launch::async,[client,id,query,job]{return client->engine->recallMemory(id,query,job->token);});
            bool timedOut=false;while(future.wait_for(10ms)!=std::future_status::ready) {
                timedOut|=Clock::now()>=job->deadline;if(timedOut)job->token.cancel();
            }
            auto value=future.get();require(!timedOut&&Clock::now()<job->deadline,"Agent API request deadline exceeded",ErrorCode::Timeout);return value;
        }
        if(method=="agent.memory.get") {
            fields(p,{"session_id","query"});const auto id=text(p,"session_id");
            require(!p.contains("query")||p["query"].is_text(),"Invalid memory query");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            return client->engine->memory(id,p["query"].text(),job->token);
        }
        static const std::map<std::string,std::string> memoryMethods{{"agent.memory.read","Read"},{"agent.memory.write","Write"},
            {"agent.memory.edit","Edit"},{"agent.memory.glob","Glob"},{"agent.memory.grep","Grep"},{"agent.memory.forget","MemoryForget"}};
        if(memoryMethods.contains(method)) {
            const auto id=text(p,"session_id");auto arguments=p;arguments.erase("session_id");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            auto future=std::async(std::launch::async,[client,id,name=memoryMethods.at(method),arguments,job,callback] {
                return client->engine->runMemoryTool(id,name,arguments,job->token,[callback](const Event& event){if(callback)callback(toJson(event));});
            });
            bool timedOut=false;while(future.wait_for(10ms)!=std::future_status::ready) {
                timedOut|=Clock::now()>=job->deadline;if(timedOut)job->token.cancel();
            }
            const auto value=future.get();require(!timedOut&&Clock::now()<job->deadline,"Agent API request deadline exceeded",ErrorCode::Timeout);
            return ii::json::Object{{"text",value.text},{"result",value.data},{"is_error",value.isError}};
        }
        static const std::map<std::string, std::string> agentMethods{{"agent.agents.run", "Agent"}, {"agent.agents.output", "AgentOutput"},
            {"agent.agents.stop", "AgentStop"}, {"agent.agents.list", "AgentList"}, {"agent.agents.profiles", "AgentProfiles"}};
        if (agentMethods.contains(method)) {
            const auto id = text(p, "session_id"); auto arguments = p; arguments.erase("session_id");
            require(client->engine->sessionMetadata(id).workingDirectory == options.workingDirectory,
                "Session belongs to a different workspace", ErrorCode::NotFound);
            auto future = std::async(std::launch::async, [client, id, name = agentMethods.at(method), arguments, job, callback] {
                return client->engine->runSubagentTool(id, name, arguments, job->token,
                    [callback](const Event& event) { if (callback) callback(toJson(event)); });
            });
            bool timedOut = false;
            while (future.wait_for(10ms) != std::future_status::ready) {
                timedOut |= Clock::now() >= job->deadline; if (timedOut) job->token.cancel();
            }
            const auto value = future.get();
            require(!timedOut && Clock::now() < job->deadline, "Agent API request deadline exceeded", ErrorCode::Timeout);
            return ii::json::Object{{"text", value.text}, {"result", value.data}, {"is_error", value.isError}};
        }
        static const std::map<std::string,std::string> teamMethods{{"agent.teams.create","TeamCreate"},{"agent.teams.delete","TeamDelete"},
            {"agent.teams.status","TeamStatus"},{"agent.teams.inbox","TeamInbox"},{"agent.teams.send","SendMessage"},
            {"agent.teams.spawn","Agent"},{"agent.teams.wait","TeamWait"},{"agent.teams.stop","TeamStop"}};
        if(teamMethods.contains(method)){
            const auto id=text(p,"session_id");auto args=p;args.erase("session_id");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            auto future=std::async(std::launch::async,[client,id,name=teamMethods.at(method),args,job,callback]{return client->engine->runTeamTool(id,name,args,job->token,
                [callback](const Event& event){if(callback)callback(toJson(event));});});
            bool timedOut=false;while(future.wait_for(10ms)!=std::future_status::ready){timedOut|=Clock::now()>=job->deadline;if(timedOut)job->token.cancel();}
            const auto value=future.get();require(!timedOut&&Clock::now()<job->deadline,"Agent API request deadline exceeded",ErrorCode::Timeout);
            return ii::json::Object{{"text",value.text},{"result",value.data},{"is_error",value.isError}};
        }
        if(method=="agent.plan.enter"||method=="agent.plan.exit"||method=="agent.questions.ask") {
            const auto id=text(p,"session_id");auto arguments=p;arguments.erase("session_id");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            auto future=std::async(std::launch::async,[client,id,method,arguments,job,callback] {
                if(method=="agent.questions.ask")return client->engine->runQuestionTool(id,arguments,job->token,
                    [callback](const Event& event){if(callback)callback(toJson(event));});
                return client->engine->runPlanTool(id,method=="agent.plan.enter"?"EnterPlanMode":"ExitPlanMode",arguments,job->token,
                    [callback](const Event& event){if(callback)callback(toJson(event));});
            });
            bool timedOut=false;while(future.wait_for(10ms)!=std::future_status::ready) {
                timedOut|=Clock::now()>=job->deadline;if(timedOut)job->token.cancel();
            }
            const auto value=future.get();require(!timedOut&&Clock::now()<job->deadline,"Agent API request deadline exceeded",ErrorCode::Timeout);
            return ii::json::Object{{"text",value.text},{"result",value.data},{"is_error",value.isError}};
        }
        if(hookControl(method)) {
            const auto id=text(p,"session_id");
            require(client->engine->sessionMetadata(id).workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            job->token.throwIfCancelled();
            if(method=="agent.hooks.cancel") {
                fields(p,{"session_id","hook_id"});const auto hookId=text(p,"hook_id",false);
                require(!p.contains("hook_id")||(!hookId.empty()&&hookId.size()<=128),"Invalid hook_id");
                return client->engine->cancelHooks(id,hookId);
            }
            fields(p,{"session_id","offset","limit"});return client->engine->hookStatus(id,integer(p,"offset",0,0,1000000),integer(p,"limit",32,1,128));
        }
        if (inputControl(method)) {
            const auto id = text(p, "session_id");
            require(client->engine->sessionMetadata(id).workingDirectory == options.workingDirectory,
                "Session belongs to a different workspace", ErrorCode::NotFound);
            if(method=="agent.plan.get") {fields(p,{"session_id"});return client->engine->planStatus(id,job->token);}
            if (method == "agent.inputs.list") {
                fields(p, {"session_id", "offset", "limit"});
                return client->engine->queuedInputs(id, integer(p, "offset", 0, 0, 1000000), integer(p, "limit", 32, 1, 100), job->token);
            }
            if (method == "agent.inputs.remove") {
                fields(p, {"session_id", "input_id"}); return client->engine->removeInput(id, text(p, "input_id"), job->token);
            }
            fields(p, {"session_id", "text", "content", "kind", "priority", "context_paths"});
            auto input = p; input.erase("session_id"); return client->engine->enqueueInput(id, input, job->token);
        }
        static const std::map<std::string, std::string> shellMethods{{"agent.shell.start", "Bash"}, {"agent.shell.output", "TaskOutput"},
            {"agent.shell.stop", "TaskStop"}, {"agent.shell.list", "ShellTaskList"}};
        if (shellMethods.contains(method)) {
            const auto id = text(p, "session_id"); auto arguments = p; arguments.erase("session_id");
            require(client->engine->sessionMetadata(id).workingDirectory == options.workingDirectory,
                "Session belongs to a different workspace", ErrorCode::NotFound);
            if (method == "agent.shell.start") {
                require(!arguments.contains("run_in_background"), "agent.shell.start always starts in the background");
                arguments["run_in_background"] = true;
            }
            bool deadlineLimited = false;
            if (method == "agent.shell.output") {
                require(!arguments.contains("block") || arguments.field("block").is_boolean(), "Invalid agent API block");
                const auto wait = integer(arguments, "timeout", 30000, 0, 600000);
                if (arguments.field("block").flag(true)) {
                    const auto remaining = std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(job->deadline - Clock::now()).count());
                    deadlineLimited = wait > remaining;
                    if (deadlineLimited) arguments["timeout"] = int(remaining);
                }
            }
            const auto value = client->engine->runShellTool(id, shellMethods.at(method), arguments, job->token,
                [callback](const Event& event) { if (callback) callback(toJson(event)); });
            require(!(deadlineLimited && value.data["retrieval_status"] == "timeout"), "Agent API request deadline exceeded", ErrorCode::Timeout);
            return ii::json::Object{{"text", value.text}, {"result", value.data}, {"is_error", value.isError}};
        }
        static const std::map<std::string, std::string> taskMethods{{"agent.tasks.create", "TaskCreate"}, {"agent.tasks.get", "TaskGet"},
            {"agent.tasks.list", "TaskList"}, {"agent.tasks.update", "TaskUpdate"}, {"agent.tasks.claim", "TaskClaim"},
            {"agent.todos.write", "TodoWrite"}, {"agent.todos.get", "TodoRead"}};
        if (taskMethods.contains(method)) {
            const auto id = text(p, "session_id"); auto arguments = p; arguments.erase("session_id");
            require(client->engine->sessionMetadata(id).workingDirectory == options.workingDirectory,
                "Session belongs to a different workspace", ErrorCode::NotFound);
            const auto value = client->engine->runTaskTool(id, taskMethods.at(method), arguments, job->token,
                [callback](const Event& event) { if (callback) callback(toJson(event)); });
            return ii::json::Object{{"text", value.text}, {"result", value.data}, {"is_error", value.isError}};
        }
        if (method == "agent.mcp.status") {
            fields(p, {});
            return ii::json::Object{{"servers", options.mcp ? options.mcp->status() : ii::json::Array{}}};
        }
        if (method == "agent.sessions.create") {
            fields(p, {"model", "system"}); const auto model = text(p, "model"), prompt = text(p, "system", false);
            require(model.size() <= 512 && prompt.size() <= options.engine.maxInputCharacters, "Agent session input exceeds limit");
            std::lock_guard lock(client->creation);
            require(client->engine->sessions().size()+client->reservedSessions < options.maxSessionsPerClient, "Agent session limit reached", ErrorCode::ResourceLimit);
            return sessionObject(client->engine->createSession(model, options.workingDirectory, prompt));
        }
        if (method == "agent.sessions.list") {
            fields(p, {"cursor", "limit"}); const auto cursor = text(p, "cursor", false); require(cursor.size() <= 128, "Invalid session cursor");
            const int limit = integer(p, "limit", 32, 1, 100); const auto ids = client->engine->sessions();
            ii::json::Array items; std::string last; bool more = false;
            for (const auto& id : ids) if (id > cursor) {
                if (items.size() == limit) { more = true; break; }
                items.push_back(ii::json::Object{{"session_id", id}}); last = id;
            }
            ii::json::Object result{{"sessions", items}}; if (more) result["next_cursor"] = last; return result;
        }
        if (method == "agent.sessions.get") {
            fields(p, {"session_id", "offset", "limit"});
            return sessionObject(session(client, p), integer(p, "offset", 0, 0, 1000000), integer(p, "limit", 32, 0, 100));
        }
        if(method=="agent.sessions.end"||method=="agent.sessions.clear") {
            const bool clear=method=="agent.sessions.clear";
            fields(p,clear?std::set<std::string>{"session_id"}:std::set<std::string>{"session_id","reason"});const auto original=client->engine->sessionMetadata(text(p,"session_id"));
            require(original.workingDirectory==options.workingDirectory,"Session belongs to a different workspace",ErrorCode::NotFound);
            auto reason=text(p,"reason",false);if(!p.contains("reason"))reason="other";
            require(std::set<std::string>{"clear","resume","logout","prompt_input_exit","other","bypass_permissions_disabled"}.contains(reason),"Invalid session exit reason");
            struct Reservation {std::shared_ptr<Client> client;bool held=false;
                ~Reservation(){if(held){std::lock_guard lock(client->creation);--client->reservedSessions;}}} reservation{client};
            if(clear) {
                std::lock_guard lock(client->creation);
                require(client->engine->sessions().size()+client->reservedSessions<options.maxSessionsPerClient,"Agent session limit reached",ErrorCode::ResourceLimit);
                ++client->reservedSessions;reservation.held=true;
            }
            {
                std::unique_lock lock(mutex);job->token.throwIfCancelled();
                require(!client->ending.contains(original.id),"Agent session is ending",ErrorCode::ModelInUse);client->ending.insert(original.id);
                auto belongs=[&](const auto& candidate){return candidate->clientId==client->id&&candidate->params["session_id"]==original.id
                    &&candidate->method!="agent.sessions.end"&&candidate->method!="agent.sessions.clear";};
                for(const auto& [_,candidate]:active)if(belongs(candidate))candidate->token.cancel();
                // Queued jobs see cancellation before entering perform(). Running
                // jobs finish their Engine admission/cleanup before SessionEnd.
                changed.wait(lock,[&]{return std::none_of(active.begin(),active.end(),[&](const auto& item){return belongs(item.second)&&item.second->running;});});
            }
            struct Finish {Impl& state;std::shared_ptr<Client> client;std::string id;
                ~Finish(){std::lock_guard lock(state.mutex);client->ending.erase(id);state.changed.notify_all();}} finish{*this,client,original.id};
            if(clear) {
                auto result=client->engine->clearSession(original.id);
                // Report the committed replacement even if cooperative cleanup
                // exceeded the request budget; do not hide its new identity.
                result["deadline_exceeded"]=Clock::now()>=job->deadline;return result;
            }
            const auto result=client->engine->endSession(original.id,reason);
            require(Clock::now()<job->deadline,"Agent API request deadline exceeded after session cleanup",ErrorCode::Timeout);
            return result;
        }
        if (method == "agent.context.get") {
            fields(p, {"session_id", "context_paths"}); const auto original = session(client, p);
            return client->engine->context(original.id, contextPaths(p, options.engine.projectContext.maxTargetPaths), job->token).toJson();
        }
        if (method == "agent.skills.list") {
            fields(p, {"session_id"}); const auto original = session(client, p);
            return client->engine->skills(original.id, job->token).toJson();
        }
        if(method=="agent.permissions.get") {
            fields(p,{"session_id"});const auto original=session(client,p);
            return client->engine->permissions(original.id,job->token);
        }
        if (method == "agent.sessions.fork") {
            fields(p, {"session_id", "through_message_id"}); const auto original = session(client, p);
            std::lock_guard lock(client->creation);
            require(client->engine->sessions().size()+client->reservedSessions < options.maxSessionsPerClient, "Agent session limit reached", ErrorCode::ResourceLimit);
            auto result = sessionObject(client->engine->forkSession(original.id, text(p, "through_message_id", false)));
            result["parent_session_id"] = original.id; return result;
        }
        const bool compactOnly = method == "agent.sessions.compact";
        const bool queuedOnly = method == "agent.inputs.run";
        if (compactOnly) fields(p, {"session_id", "instructions", "options"});
        else if (queuedOnly) fields(p, {"session_id", "options", "max_turns", "context_paths"});
        else fields(p, {"session_id", "prompt", "content", "options", "max_turns", "context_paths", "skill", "skill_arguments"});
        // Admission needs the authenticated workspace, not a second full transcript
        // scan and exclusive lease before Engine validates and acquires it.
        const auto original = client->engine->sessionMetadata(text(p, "session_id"));
        require(original.workingDirectory == options.workingDirectory, "Session belongs to a different workspace", ErrorCode::NotFound);
        RunRequest request{original.id, compactOnly || queuedOnly ? std::string() : text(p, "prompt", !p.contains("skill")&&!p.contains("content")), generationOptionsFromJson(object(p, "options")), integer(p, "max_turns", options.maxTurns, 1, options.maxTurns)};
        require(!p.contains("content") || p["content"].is_array(), "Content must be an array");request.content=p["content"].array();
        request.contextPaths = contextPaths(p, options.engine.projectContext.maxTargetPaths);
        request.skill = text(p, "skill", false); request.skillArguments = text(p, "skill_arguments", false);
        job->token.throwIfCancelled();
        require(Clock::now() < job->deadline, "Agent API request deadline exceeded", ErrorCode::Timeout);
        std::uint64_t sequence = 0;
        auto observe = [&](const Event& event) {
            auto value = toJson(event); value["sequence"] = double(++sequence);
            require(sequence <= 200000 && ii::json::serialize(value).size() <= options.maxResultBytes,
                "Agent API event exceeds limit", ErrorCode::ResourceLimit);
            if (callback) callback(value);
        };
        auto handle = compactOnly ? client->engine->compact({original.id, request.generation, text(p, "instructions", false)}, observe)
            : queuedOnly ? client->engine->runQueued(std::move(request), observe) : client->engine->run(std::move(request), observe);
        bool timedOut = false;
        while (handle.result.wait_for(10ms) != std::future_status::ready) {
            timedOut |= Clock::now() >= job->deadline;
            if (job->token.isCancelled() || timedOut) handle.cancel();
        }
        auto result = handle.result.get();
        require(!timedOut && Clock::now() < job->deadline, "Agent API request deadline exceeded", ErrorCode::Timeout);
        return toJson(result);
    }
    void execute(std::shared_ptr<Client> client, std::shared_ptr<Job> job, RpcEventCallback callback) {
        ii::json::Item result; std::exception_ptr failure;
        try {
            job->token.throwIfCancelled(); require(Clock::now() < job->deadline, "Agent API request expired in queue", ErrorCode::Timeout);
            {std::lock_guard lock(mutex);job->token.throwIfCancelled();job->running=true;}
            result = perform(client, job, std::move(callback));
            require(ii::json::serialize(result.object()).size() <= options.maxResultBytes,
                "Agent API result exceeds limit", ErrorCode::ResourceLimit);
        } catch (...) { failure = std::current_exception(); }
        { std::lock_guard lock(mutex); active.erase(job->id);changed.notify_all(); }
        if (failure) job->promise->set_exception(failure); else job->promise->set_value(std::move(result));
    }
    RpcHandle dispatch(std::string method, ii::json::Object params, std::string credential, RpcEventCallback callback) {
        std::lock_guard lock(mutex); auto client = authenticateLocked(credential);
        require(std::ranges::contains(methods(), method), "Unknown agent API method", ErrorCode::NotFound);
        require(!client->ending.contains(params.field("session_id").text()),"Agent session is ending",ErrorCode::ModelInUse);
        require(ii::json::serialize(params).size() <= options.maxResultBytes, "Agent API parameters exceed limit", ErrorCode::ResourceLimit);
        auto promise = std::make_shared<std::promise<ii::json::Item>>(); RpcHandle handle{uuid(), {}, promise->get_future().share()};
        // These bounded broker operations never acquire an Engine/session lease or
        // enter the worker pools that may already be waiting for this answer.
        if(method=="agent.procedures.list"||method=="agent.procedures.respond") {
            if(method.ends_with(".list")) {
                fields(params,{"session_id","after","limit"});const auto cursor=params.field("after");const auto after=cursor.number();
                require(cursor.missing()||(cursor.is_number()&&after>=0&&after<=9007199254740991.0&&std::floor(after)==after),"Invalid procedure cursor");
                promise->set_value(client->engine->procedures(text(params,"session_id"),std::int64_t(after),integer(params,"limit",128,1,128)));
            }else {
                fields(params,{"procedure_id","response"});require(params["response"].is_object(),"Procedure response must be an object");
                promise->set_value(client->engine->respondProcedure(text(params,"procedure_id"),params["response"].object()));
            }
            return handle;
        }
        if(method=="agent.permissions.pending"||method=="agent.permissions.respond") {
            require(bool(client->permissionRequests),"Remote permission requests are disabled",ErrorCode::RuntimeUnavailable);
            if(method.ends_with(".pending")) {
                fields(params,{"after","limit"});const auto after=params.field("after");const auto cursor=after.number();
                require(after.missing()||(after.is_number()&&cursor>=0&&cursor<=9007199254740991.0&&std::floor(cursor)==cursor),"Invalid permission cursor");
                promise->set_value(client->permissionRequests->pending(std::int64_t(cursor),integer(params,"limit",32,1,128),std::min(options.maxResultBytes,64*1024*1024)));
            } else {
                fields(params,{"request_id","decision"});require(params["decision"].is_object(),"Permission decision must be an object");
                promise->set_value(client->permissionRequests->respond(text(params,"request_id"),params["decision"].object()));
            }
            return handle;
        }
        if (method == "agent.cancel" || method == "agent.status") {
            fields(params, {"request_id"}); const auto found = active.find(text(params, "request_id"));
            require(found != active.end() && found->second->clientId == client->id, "Agent request was not found", ErrorCode::NotFound);
            const auto job = found->second;
            if (method == "agent.cancel") { job->token.cancel(); promise->set_value(ii::json::Object{{"cancel_requested", true}}); }
            else promise->set_value(ii::json::Object{{"request_id", job->id}, {"method", job->method}, {"session_id", job->params.field("session_id")},
                {"state", job->running ? "running" : "queued"}, {"cancel_requested", job->token.isCancelled()}});
            return handle;
        }
        const bool control = dreamControl(method) || extractionControl(method) || hookControl(method) || inputControl(method) || teamControl(method) || method == "agent.sessions.end" || method == "agent.sessions.clear" || method == "agent.agents.output" || method == "agent.agents.stop" || method == "agent.agents.list";
        const auto used = std::count_if(active.begin(), active.end(), [control](const auto& item) { return item.second->inputControl == control; });
        const auto capacity = control ? options.maxConcurrentInputControls + options.maxQueuedInputControls
            : options.maxConcurrentRequests + options.maxQueuedRequests;
        require(used < capacity, "Agent API queue is full", ErrorCode::QueueFull);
        auto job = std::make_shared<Job>(); job->id = handle.requestId; job->method = std::move(method); job->params = std::move(params);
        job->inputControl = control;
        job->clientId = client->id; job->token = handle.cancellation; job->promise = std::move(promise);
        job->deadline = Clock::now() + std::chrono::milliseconds(options.requestTimeoutMs);
        active.emplace(job->id, job); auto self = shared_from_this();
        auto& pool = control ? inputWorkers : workers;
        try {work::submit(*pool,[self,client,job,callback=std::move(callback)] {self->execute(client,job,callback);});} catch(...){active.erase(job->id);throw;}
        return handle;
    }
    void stop() {
        std::lock_guard join(joining);
        { std::lock_guard lock(mutex); stopping = true; for (const auto& [id, job] : active) job->token.cancel();
            for(const auto& [id,client]:clients)if(client->permissionRequests)client->permissionRequests->close(); }
        work::finish(*workers);
        work::finish(*inputWorkers);
        for (const auto& [id, client] : clients) client->engine->close();
        for (const auto& [id, client] : clients) if(client->teams)client->teams->close();
        for (const auto& [id, client] : clients) if (client->subagents) client->subagents->close();
        { std::lock_guard lock(mutex); clients.clear(); stateLock.reset(); }
    }
};
Api::Api(std::shared_ptr<Model> model, std::shared_ptr<ToolRegistry> registry,
    std::shared_ptr<const PermissionPolicy> policy, ApiOptions options)
    : d(std::make_shared<Impl>(std::move(model), std::move(registry), std::move(policy), std::move(options))) {}
Api::~Api() { d->stop(); }
bool Api::isControlMethod(const std::string& method) const {
    return method=="agent.procedures.list"||method=="agent.procedures.respond"||dreamControl(method)||extractionControl(method)||hookControl(method)||teamControl(method)||method=="agent.plan.get"||method=="agent.permissions.pending"||method=="agent.permissions.respond"||method=="agent.cancel"||method=="agent.status";
}
RpcHandle Api::dispatch(std::string method, ii::json::Object params, std::string credential, RpcEventCallback callback) {
    return d->dispatch(std::move(method), std::move(params), std::move(credential), std::move(callback));
}
void Api::close() { d->stop(); }
}
