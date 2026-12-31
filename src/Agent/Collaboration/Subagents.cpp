#include <AgentWorkers.h>
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Time/Utc.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <vector>
#include <set>
#include <filesystem>
#include <AgentFiles.h>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Subagents.h>
#include <iiMultimodalAgent/agent/HookAgent.h>
#include <iiMultimodalAgent/agent/SkillsInternal.h>
#include <iiMultimodalAgent/agent/PermissionRules.h>
#include <iiMultimodalAgent/agent/SessionOwners.h>
#include <iiMultimodalAgent/agent/PlanningFiles.h>
#include <condition_variable>
#include <map>
#include <mutex>
#include <chrono>
#include <algorithm>
#include <cmath>

namespace iiMultimodalAgent::agent {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
void require(bool condition, const std::string& message, ErrorCode code = ErrorCode::InvalidArgument) { if (!condition) throw Error(code,message); }
std::string uuid() { return iiLocalLLM::detail::requestId(); }
bool nested(const std::string& path,const std::string& root) { return path==root || path.starts_with(root+'/'); }
bool terminal(const std::string& s) { return s!="running" && s!="queued"; }
ii::json::Object publicState(const ii::json::Object& state) {
    ii::json::Object result;
    for(const auto& key:{"agentId","agent_type","session_id","model","status","description","finished","retrieval_status","tool_uses","duration_ms","result","error","delivery_error","notification_id","notification_transfer_error","skill","reused","execution_phase","parent_run_id","parent_procedure_id"})
        if(state.contains(key))result.set(key,state[key]);
    return result;
}
ii::json::Object profileJson(const SubagentDefinition& p) {
    return p.toJson(true);
}
bool matches(const std::string& name,const ii::json::Array& patterns) {
    for(const auto& p:patterns) if(agent_text::Pattern(agent_text::wildcard(p.text(),true)).search(name).matched()) return true;
    return false;
}
bool allowed(const ToolDefinition& t,const ii::json::Object& p) {
    return t.name!="Agent" && t.name!="SessionSearch" && t.metadata["source"]!="builtin.subagent" && matches(t.name,p["tools"].array())
        && !matches(t.name,p["disallowed_tools"].array()) && (!p["read_only"].flag() || t.readOnly);
}
class ScopedModel final : public Model {
    std::shared_ptr<Model> model; ii::json::Object original,current;
    ModelRequest filtered(ModelRequest r) const {
        std::erase_if(r.tools,[&](const auto& t){return !(r.verificationAgent&&t.name=="StructuredOutput"&&t.metadata["source"]=="builtin.hook.output")
            &&(!allowed(t,original)||!allowed(t,current));});return r;
    }
public:
    ScopedModel(std::shared_ptr<Model> m,ii::json::Object o,ii::json::Object c):model(std::move(m)),original(std::move(o)),current(std::move(c)){}
    ModelReply generate(const ModelRequest& r,const CancellationToken& t,const TextCallback& cb) override {return model->generate(filtered(r),t,cb);}
    std::optional<ContextBudget> measure(const ModelRequest& r,const CancellationToken& t) override {return model->measure(filtered(r),t);}
};
class ScopedPolicy final : public PermissionPolicy {
    std::shared_ptr<const PermissionPolicy> parent; ii::json::Object original,current;
public:
    ScopedPolicy(std::shared_ptr<const PermissionPolicy> p,ii::json::Object o,ii::json::Object c):parent(std::move(p)),original(std::move(o)),current(std::move(c)){}
    std::vector<std::string> workingDirectories(const ToolContext& c) const override { return parent->workingDirectories(c); }
    ii::json::Object describe(const ToolContext& c) const override {
        auto result=parent->describe(c);result["parent_mode"]=result["mode"];
        for(const auto& profile:{original,current}) {
            if(profile["permission_mode"]=="plan")result["mode"]="plan";
            else if(profile["permission_mode"]=="dontAsk"&&result["mode"]!="plan")result["mode"]="dontAsk";
        }
        return result;
    }
    void applyUpdates(const ii::json::Array& updates,const ToolContext& c) const override {parent->applyUpdates(updates,c);}
    void inheritSession(const ToolContext& from,const ToolContext& to) const override {parent->inheritSession(from,to);}
    void forgetSession(const ToolContext& c) const override {parent->forgetSession(c);}
    PermissionDecision decide(const ToolDefinition& t,const ii::json::Object& a,const ToolContext& c) const override {
        if(!(c.verificationAgent&&t.name=="StructuredOutput"&&t.metadata["source"]=="builtin.hook.output")
            &&(!allowed(t,original)||!allowed(t,current))) return {PermissionBehavior::Deny,"Tool is outside this subagent's scope"};
        auto decision=parent->decide(t,a,c);
        for(const auto& p:{original,current}) {
            const auto mode=p["permission_mode"].text();
            auto planContext=c;planContext.permissionMode=PermissionMode::Plan;
            if(mode=="plan" && RulePolicy(PermissionMode::Plan).decide(t,a,planContext).behavior==PermissionBehavior::Deny)
                return {PermissionBehavior::Deny,"Subagent plan mode forbids this tool"};
            if(mode=="dontAsk" && decision.behavior==PermissionBehavior::Ask)
                return {PermissionBehavior::Deny,"Subagent dontAsk mode cannot request permission"};
        }
        return decision;
    }
};
void checkProfile(const SubagentDefinition& p) {
    static const agent_text::Pattern name("\\A[A-Za-z0-9][A-Za-z0-9_.:-]{0,127}\\z");
    require(name.search(p.name).matched() && !ii::core::trim_ascii(p.description).empty() && p.description.size()<=4096
        && p.systemPrompt.size()<=1024*1024 && p.model.size()<=256 && p.maxTurns>=1 && p.maxTurns<=10000
        && p.tools.size()<=256 && p.disallowedTools.size()<=256 && p.skills.size()<=128
        && p.initialPrompt.size()<=65536 && !p.initialPrompt.contains('\0'),"Invalid subagent definition");
    require(std::set<std::string>{"","default","inherit","acceptEdits","dontAsk","bypassPermissions","plan","auto"}.contains(p.permissionMode),"Invalid subagent permission mode");
    for(const auto* patterns:{&p.tools,&p.disallowedTools})for(const auto& pattern:*patterns) require(!pattern.empty() && pattern.size()<=256 && !pattern.contains('\0'),"Invalid subagent tool pattern");
}
}
class Subagents::Impl {
public:
    std::shared_ptr<Model> model;
    std::shared_ptr<ToolRegistry> registry;
    std::shared_ptr<const PermissionPolicy> policy;
    EngineOptions parent;
    SubagentOptions options;
    SessionStore parentStore,children;
    InputQueue notifications;
    iiFileProvider::native::FileLease ownership;
    work::Workers pool;
    mutable std::mutex mutex;
    std::mutex transferring;
    mutable std::condition_variable changed;
    bool stopping=false;
    struct Job { ii::json::Object state; CancellationToken token; bool done=true; bool awaitingForeground=false; RunResult outcome; std::shared_ptr<Procedures> procedures; std::string procedureOwner; };
    std::map<std::string,std::shared_ptr<Job>> jobs;
    std::unique_ptr<detail::SessionOwners> owners;
    static std::string rootPath(std::string path,const std::string& workspace) {
        require(!ii::core::trim_ascii(path).empty() && !iiFileProvider::fsio::PathInfo(path).linked() && iiFileProvider::fsio::ensureDirectory(path),"Cannot create subagent state",ErrorCode::StorageFailure);
        path=iiFileProvider::fsio::PathInfo(path).canonical();
        require(!path.empty() && !nested(path,workspace) && !nested(workspace,path),"Subagent state and workspace must be disjoint");
        require(iiFileProvider::fsio::setMode(path,
                std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec),"Cannot protect subagent state",ErrorCode::StorageFailure);
        return path;
    }
    static std::string sessionPath(const std::string& path,const std::string& workspace) {
        const auto root=rootPath(path,workspace);const auto sessions=iiFileProvider::fsio::PathInfo(root).join("sessions");
        require(!iiFileProvider::fsio::PathInfo(sessions).linked(),"Subagent sessions directory is a symlink",ErrorCode::StorageFailure);return sessions;
    }
    Impl(std::shared_ptr<Model> m,std::shared_ptr<ToolRegistry> r,std::shared_ptr<const PermissionPolicy> p,EngineOptions e,SubagentOptions o)
        :model(std::move(m)),registry(std::move(r)),policy(std::move(p)),parent(std::move(e)),options(std::move(o)),
         parentStore(parent.sessionsDirectory),children(sessionPath(options.stateDirectory,iiFileProvider::fsio::PathInfo(options.workingDirectory).canonical())),
         notifications(iiFileProvider::fsio::PathInfo(parent.sessionsDirectory).join("inputs"),parent.inputQueue),ownership(iiFileProvider::fsio::PathInfo(options.stateDirectory).join("agents.lock")) {
        require(model && registry && policy && options.maxConcurrent>=1 && options.maxConcurrent<=64 && options.maxRecords>=1 && options.maxRecords<=10000
            && options.maxTurns>=1 && options.maxTurns<=10000 && options.maxRuntimeMs>=1 && options.maxRuntimeMs<=86400000
            && options.definitions.size()<=128 && options.allowedModels.size()<=128 && options.modelAliases.size()<=128,"Invalid subagent host configuration");
        options.workingDirectory=iiFileProvider::fsio::PathInfo(options.workingDirectory).canonical(); options.stateDirectory=iiFileProvider::fsio::PathInfo(options.stateDirectory).canonical();
        if(parent.projectMemoryEnabled&&parent.projectMemory.directory.empty())
            parent.projectMemory.directory=iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(parent.sessionsDirectory).join("memory")).absolute();
        require(!options.workingDirectory.empty() && iiFileProvider::fsio::PathInfo(options.workingDirectory).directory() && !iiFileProvider::fsio::PathInfo(options.workingDirectory).root(),"Invalid subagent workspace");
        require(!iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(options.stateDirectory).join("agents.lock")).linked(),"Subagent ownership lock is a symlink",ErrorCode::StorageFailure);
        require(ownership.acquire(),"Subagent store already owned or inaccessible",ErrorCode::AlreadyExists);
        owners=std::make_unique<detail::SessionOwners>(iiFileProvider::fsio::PathInfo(options.stateDirectory).join("session-owners.json"),options.maxRecords);
        if(options.definitions.empty() && !options.profiles.enabled) options.definitions.push_back(SubagentDefinition{});
        std::set<std::string> names; for(const auto& definition:options.definitions) {checkProfile(definition);require(!names.contains(definition.name),"Duplicate subagent definition");names.insert(definition.name);}
        for(const auto& name:options.allowedModels) require(!ii::core::trim_ascii(name).empty() && name.size()<=256,"Invalid allowed subagent model");
        for(auto i=options.modelAliases.begin();i!=options.modelAliases.end();++i)
            require(!ii::core::trim_ascii(i->first).empty()&&i->first.size()<=256&&!i->first.contains('\0')
                &&!ii::core::trim_ascii(i->second).empty()&&i->second.size()<=256&&!i->second.contains('\0'),"Invalid subagent model alias");
        // Additional tools include the parent's orchestration owner. Children get
        // a fresh engine and a scoped snapshot of the underlying tool registry.
        parent.forkedSkill = {}; // Children cannot recursively delegate through Skill.
        std::erase_if(parent.additionalTools, [](const Tool& t){return t.definition.name=="Agent"||t.definition.metadata["source"]=="builtin.subagent";});
        if(parent.additionalToolsProvider) parent.additionalToolsProvider=[provider=std::move(parent.additionalToolsProvider)]{
            auto tools=provider();std::erase_if(tools, [](const Tool& t){return t.definition.name=="Agent"||t.definition.metadata["source"]=="builtin.subagent";});return tools;
        };
        pool.emplace(work::limits(options.maxConcurrent,options.maxRecords));
        const auto files=iiFileProvider::fsio::PathInfo(options.stateDirectory).names({.prefix="agent-", .suffix=".json", .kind=iiFileProvider::fsio::Listing::Kind::files, .hidden=true});
        require(files.size()<=options.maxRecords,"Subagent record limit exceeded",ErrorCode::ResourceLimit);
        for(const auto& name:files) {
            const auto id=name.substr(0,name.size()-(5)); safeId(id); const auto path=iiFileProvider::fsio::PathInfo(options.stateDirectory).join(name);
            require(!iiFileProvider::fsio::PathInfo(path).linked(),"Subagent record is a symlink",ErrorCode::StorageFailure);
            iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openRead(file,filePathForIO),"Cannot read subagent record",ErrorCode::StorageFailure);
            const auto bytes=agent_files::read(file,8*1024*1024+1);require(bytes.size()<=8*1024*1024 && (file.pos()==file.size()),"Subagent record exceeds limit",ErrorCode::ResourceLimit);
            const auto doc=ii::json::read_document(bytes).value_or(ii::json::Item{});auto state=doc.object();
            require(doc.is_object() && state["schema"]=="iisacc.subagent/1" && state["agentId"]==id
                && state["parent_session_id"].is_text() && state["session_id"].is_text() && state["profile"].is_object()
                && std::set<std::string>{"queued","running","completed","cancelled","failed","turn_limit","interrupted","deferred"}.contains(state["status"].text()),"Corrupt subagent record",ErrorCode::ProtocolError);
            const auto child=children.metadata(state["session_id"].text());require(child.model==state["model"] && child.workingDirectory==options.workingDirectory,"Subagent transcript identity mismatch",ErrorCode::ProtocolError);
            if(state.contains("notification_refs")) {
                require(state["notification_refs"].is_array()&&state["notification_refs"].array().size()<=10000,"Invalid notification receipts",ErrorCode::ProtocolError);
                std::set<std::string> seen;
                for(const auto& value:state["notification_refs"].array()) {
                    const auto ref=value.object();const auto id=ref["id"].text(),owner=ref["owner"].text();
                    require(value.is_object()&&ref.size()==2&&!id.empty()&&id.size()<=128&&!owner.empty()&&owner.size()<=128&&!seen.contains(id),"Invalid notification receipt",ErrorCode::ProtocolError);seen.insert(id);
                }
            }
            auto job=std::make_shared<Job>();job->state=state;
            file.close(); // Release the previous Windows record before atomic recovery writes.
            if(!terminal(state["status"].text())) {job->state["status"]="interrupted";job->state["error"]="Previous host ended without a final outcome; execution was not repeated.";write(*job);}
            jobs.emplace(id,std::move(job));
        }
        std::set<std::string> known;for(const auto& [id,_]:jobs)known.insert(id);owners->validateKnown(known);
        for(const auto& [_,job]:jobs)try {moveNotification(*job);}catch(const std::exception& error) {
            job->state["notification_transfer_error"]=std::string(error.what());
        }
    }
    static void safeId(const std::string& id) {
        static const agent_text::Pattern pattern("\\Aagent-[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\\z");
        require(pattern.search(id).matched(),"Invalid subagent ID");
    }
    void write(const Job& job) const {
        const auto id=job.state["agentId"].text();safeId(id);const auto path=iiFileProvider::fsio::PathInfo(options.stateDirectory).join(id+".json");
        require(!iiFileProvider::fsio::PathInfo(path).linked(),"Subagent record is a symlink",ErrorCode::StorageFailure);
        const auto bytes=ii::json::serialize(job.state)+'\n';require(bytes.size()<=8*1024*1024,"Subagent record exceeds limit",ErrorCode::ResourceLimit);
        iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(path);
        require(agent_files::stage(file,filePathForSave) && file.setPermissions(std::filesystem::perms::owner_read|std::filesystem::perms::owner_write)
            && agent_files::write(file.device(),bytes)==bytes.size() && file.commit().succeeded,"Cannot commit subagent record",ErrorCode::StorageFailure);
    }
    std::shared_ptr<Job> owned(const std::string& parentId,const std::string& id) const {
        safeId(id);const auto it=jobs.find(id);require(it!=jobs.end() && owner(*it->second)==parentId,"Subagent not found",ErrorCode::NotFound);return it->second;
    }
    std::string owner(const Job& job) const {return owners->owner(job.state["agentId"].text(),job.state["parent_session_id"].text());}
    static ii::json::Array notificationRefs(const Job& job) {
        if(job.state.contains("notification_refs"))return job.state["notification_refs"].array();
        const auto id=job.state["notification_id"].text();
        return id.empty()?ii::json::Array{}:ii::json::Array{ii::json::Object{{"id",id},{"owner",job.state["notification_owner"].text(job.state["parent_session_id"].text())}}};
    }
    ii::json::Array pendingRefs(const ii::json::Array& refs) {
        std::map<std::string,std::vector<std::string>> groups;for(const auto& value:refs){const auto ref=value.object();groups[ref["owner"].text()].push_back(ref["id"].text());}
        ii::json::Array result;for(auto it=groups.cbegin();it!=groups.cend();++it) {
            std::vector<std::string> pending;notifications.transferNotifications(it->first,it->first,it->second,{},&pending);
            for(const auto& id:pending)result.push_back(ii::json::Object{{"id",id},{"owner",it->first}});
        }
        return result;
    }
    void moveNotification(Job& job) {
        std::string to;ii::json::Array refs;
        {std::lock_guard lock(mutex);to=owner(job);refs=notificationRefs(job);}
        if(refs.empty())return;
        std::map<std::string,std::vector<std::string>> groups;for(const auto& value:refs){const auto ref=value.object();groups[ref["owner"].text()].push_back(ref["id"].text());}
        // Delivery preparation may inspect child state. Never hold the child
        // mutex while waiting on an input delivery lock.
        ii::json::Array remaining;
        for(auto it=groups.cbegin();it!=groups.cend();++it) {
            std::vector<std::string> pending;notifications.transferNotifications(it->first,to,it->second,{},&pending);
            for(const auto& id:pending)remaining.push_back(ii::json::Object{{"id",id},{"owner",to}});
        }
        {std::lock_guard lock(mutex);
            // A trusted host may resume a child during queue I/O. Keep any new
            // invocation's receipts, replacing only the captured stable IDs.
            std::set<std::string> captured;for(const auto& value:refs)captured.insert(value.object()["id"].text());
            for(const auto& value:notificationRefs(job))if(!captured.contains(value.object()["id"].text()))remaining.push_back(value);
            auto updated=job;updated.state["notification_refs"]=remaining;updated.state["notification_owner"]=to;updated.state.erase("notification_transfer_error");
            write(updated);job.state=std::move(updated.state);}
    }
    bool modelAllowed(const std::string& name,const std::string& parentModel,const SubagentDefinition& p) const {
        return name==parentModel || std::ranges::contains(options.allowedModels, name) || std::ranges::contains(agent_text::values(options.modelAliases),name)
            || ((p.source=="host" || !options.profiles.enabled) && !p.model.empty() && name==p.model);
    }
    void stopShells(const std::string& id) const {
        const auto source=registry->snapshot();Tool list,stop;
        for(const auto& t:source->definitions()) if(t.metadata["source"]=="builtin.shell.control") {
            if(t.name=="ShellTaskList")list=source->get(t.name);
            if(t.name=="TaskStop")stop=source->get(t.name);
        }
        if(!list.execute||!stop.execute)return;
        const ToolContext context{id,{},options.workingDirectory};
        const auto tasks=[&]{
            ii::json::Array values;int offset=0;
            do {
                const auto page=list.execute({{"offset",offset},{"limit",100}},context);
                require(!page.isError,"Cannot list child background shells",ErrorCode::RuntimeFailure);
                for(const auto& value:page.data["tasks"].array())values.push_back(value);
                const auto next=page.data["next_offset"].int32(-1);
                require(next==-1||(next>offset&&next<=1000000),"Invalid child shell list cursor",ErrorCode::ProtocolError);
                offset=next;
            }while(offset!=-1);
            return values;
        };
        for(const auto& value:tasks()) {
            const auto task=value.object();
            if(task["status"]=="pending"||task["status"]=="running") {
                try {
                    const auto result=stop.execute({{"task_id",task["task_id"]}},context);
                    require(!result.isError,"Cannot stop child background shell",ErrorCode::RuntimeFailure);
                }catch(const Error&) {
                    bool finished=false;
                    for(const auto& fresh:tasks()) {
                        const auto observed=fresh.object();
                        if(observed["task_id"]==task["task_id"])
                            finished=std::set<std::string>{"completed","failed","killed","interrupted"}.contains(observed["status"].text());
                    }
                    if(!finished)throw;
                }
            }
        }
    }
    void execute(std::shared_ptr<Job> job,RunRequest request,SubagentDefinition definition,
        std::function<void(const ii::json::Object&)> progress) noexcept {
        const auto started=Clock::now(); RunResult result;result.sessionId=request.sessionId;
        try {
            ii::json::Object original,current=profileJson(definition),hookContext;
            const auto invocation = [&] {
                std::lock_guard lock(mutex);
                job->state["status"]="running";original=job->state["profile"].object();write(*job);
                return job->state;
            }();
            // Even a non-const JSON subscript used for reading may insert a
            // missing key. Read the immutable invocation snapshot outside the
            // mutex while output/list inspect the shared ownership record.
            hookContext={{"agent_id",invocation["agentId"]},{"agent_type",definition.name},{"parent_session_id",invocation["parent_session_id"]}};
            hookContext["transcript_path"]=iiFileProvider::fsio::PathInfo(options.stateDirectory).join("sessions/"+request.sessionId+"/transcript.jsonl");
            if(invocation["parent_plan_mode"].flag()){original["permission_mode"]="plan";current["permission_mode"]="plan";}
            auto scopedPolicy=std::make_shared<ScopedPolicy>(policy,original,current);
            const auto planDirectory=invocation["parent_plans_directory"].text(
                parent.planToolsEnabled?iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(parent.sessionsDirectory).join("plans")).absolute():std::string());
            auto scoped=std::make_shared<ToolRegistry>();const auto source=registry->snapshot();
            for(const auto& t:source->definitions()) if(allowed(t,original)&&allowed(t,current)) {
                scoped->add(detail::protectPlanningFiles(source->get(t.name),planDirectory));
            }
            auto eo=parent;eo.sessionsDirectory=iiFileProvider::fsio::PathInfo(options.stateDirectory).join("sessions");eo.maxConcurrentRuns=1;eo.maxQueuedRuns=0;
            eo.procedures=job->procedures;eo.procedureOwnerSessionId=job->procedureOwner;
            eo.parentProcedureId=invocation["parent_procedure_id"].text();eo.procedureAgentId=invocation["agentId"].text();
            eo.sessionStartHooks=false;eo.maxAsyncHookWakeRuns=0;eo.planToolsEnabled=false;eo.userQuestionsEnabled=false;request.userPrompt=false;
            eo.memoryExtraction.enabled=false;
            eo.sessionHistoryEnabled=false;
            eo.memoryDream.automatic=false;
            eo.hooks.clear();for(const auto& hook:parent.hooks)eo.hooks.push_back([hook,hookContext](HookInput input,const CancellationToken& token){
                for(auto i=hookContext.begin();i!=hookContext.end();++i)input.context[i->first]=i->second;
                if(input.kind==HookKind::Stop)input.kind=HookKind::SubagentStop;
                return hook(input,token);
            });
            eo.toolFilter=[original,current,parentFilter=parent.toolFilter](const ToolDefinition& t){
                return allowed(t,original)&&allowed(t,current)&&(!parentFilter||parentFilter(t));
            };
            const ToolDefinition search{"ToolSearch",{}, {}, {},true};eo.toolSearch.enabled &= eo.toolFilter(search);
            const ToolDefinition skill{"Skill",{}, {}, {},true};eo.skills.enabled &= allowed(skill,original)&&allowed(skill,current);
            Engine engine(std::make_shared<ScopedModel>(model,original,current),scoped,scopedPolicy,eo);
            std::string startFeedback;
            std::shared_ptr<ModelHookContext> modelContext;
            if(!parent.hooks.empty()) {
                modelContext=std::make_shared<ModelHookContext>();modelContext->model=std::make_shared<ScopedModel>(model,original,current);
                modelContext->session=std::make_shared<Session>(children.load(request.sessionId));modelContext->modelName=modelContext->session->model;
                modelContext->registry=std::make_shared<ToolRegistry>();const auto snapshot=registry->snapshot();
                for(auto tool:parent.additionalTools)snapshot->add(std::move(tool));
                if(parent.additionalToolsProvider)for(auto tool:parent.additionalToolsProvider())snapshot->add(std::move(tool));
                for(const auto& tool:snapshot->definitions())if(allowed(tool,original)&&allowed(tool,current))
                    modelContext->registry->add(detail::protectPlanningFiles(snapshot->get(tool.name),planDirectory));
                modelContext->tools=modelContext->registry->definitions();modelContext->policy=scopedPolicy;
                modelContext->executionContext={request.sessionId,{},options.workingDirectory};
                modelContext->executionContext.asyncHooks=engine.hookScope(request.sessionId);
                modelContext->executionContext.hookCancellation=job->token;
                auto verifierOptions=parent;verifierOptions.sessionsDirectory=iiFileProvider::fsio::PathInfo(options.stateDirectory).join("sessions");
                verifierOptions.toolFilter=[original,current,filter=parent.toolFilter](const ToolDefinition& tool){return allowed(tool,original)&&allowed(tool,current)&&(!filter||filter(tool));};
                modelContext->agentExecutor=detail::hookAgentExecutor(verifierOptions,parent.taskToolsEnabled
                    ?std::make_shared<TaskStore>(iiFileProvider::fsio::PathInfo(verifierOptions.sessionsDirectory).join("tasks")):nullptr);
            }
            for(const auto& hook:parent.hooks) {
                job->token.throwIfCancelled();
                auto startContext=hookContext;startContext["permission_mode"]=scopedPolicy->describe({request.sessionId,{},options.workingDirectory,{},job->token})["mode"].text("unknown");
                const auto value=hook({HookKind::SubagentStart,request.sessionId,{}, {},{},request.prompt,startContext,modelContext},job->token);
                if(progress)for(const auto& diagnostic:value.diagnostics)
                    progress(ii::json::Object{{"agentId",hookContext["agent_id"]},{"event",toJson(Event{EventKind::Hook,{},request.sessionId,{}, {},diagnostic.object()})}});
                if(value.stop)throw Error(ErrorCode::Cancelled,value.stopReason.empty()?std::string("Stopped by SubagentStart hook"):value.stopReason);
                require(!value.block,"SubagentStart hook blocked execution: "+value.feedback);
                if(!value.feedback.empty()){if(!startFeedback.empty())startFeedback+='\n';startFeedback+=value.feedback;}
                require(startFeedback.size()<=parent.maxInputCharacters,"SubagentStart context exceeds input limit",ErrorCode::ResourceLimit);
            }
            if(!startFeedback.empty()) {
                job->token.throwIfCancelled();auto lease=children.acquire(request.sessionId);
                Message message{uuid(),MessageRole::User,startFeedback};message.metadata={{"iilocal.subagent_start",hookContext}};lease->append(message);
            }
            job->token.throwIfCancelled();
            require(Clock::now()-started<std::chrono::milliseconds(options.maxRuntimeMs),"Subagent runtime deadline exceeded",ErrorCode::Timeout);
            auto handle=engine.run(request,[&,agentId=invocation["agentId"].text()](const Event& event){
                if(event.kind==EventKind::ToolStarted) {std::lock_guard lock(mutex);job->state["tool_uses"]=job->state["tool_uses"].int32()+1;}
                if(progress) progress(ii::json::Object{{"agentId",agentId},{"event",toJson(event)}});
            });
            bool deadline=false;
            while(handle.result.wait_for(5ms)!=std::future_status::ready) {
                if(job->token.isCancelled()) handle.cancel();
                if(Clock::now()-started>=std::chrono::milliseconds(options.maxRuntimeMs)) {deadline=true;handle.cancel();}
            }
            result=handle.result.get();
            if(deadline || Clock::now()-started>=std::chrono::milliseconds(options.maxRuntimeMs)) {result.status=RunStatus::Failed;result.errorCode=ErrorCode::Timeout;result.errorMessage="Subagent runtime deadline exceeded";}
        } catch(const Error& error) {result.status=error.code()==ErrorCode::Cancelled?RunStatus::Cancelled:RunStatus::Failed;result.errorCode=error.code();result.errorMessage=std::string(error.what());}
          catch(const std::exception& error) {result.status=RunStatus::Failed;result.errorCode=ErrorCode::RuntimeFailure;result.errorMessage=std::string(error.what());}
          catch(...) {result.status=RunStatus::Failed;result.errorCode=ErrorCode::RuntimeFailure;result.errorMessage="Unknown subagent failure";}
        try { stopShells(request.sessionId);policy->forgetSession({request.sessionId,{},options.workingDirectory}); }
        catch(const Error& error) {result.status=RunStatus::Failed;result.errorCode=error.code();result.errorMessage="Child cleanup: "+std::string(error.what());}
        catch(const std::exception& error) {result.status=RunStatus::Failed;result.errorCode=ErrorCode::RuntimeFailure;result.errorMessage="Child cleanup: "+std::string(error.what());}
        try {
            // Serialize completion publication with trusted ownership transfer.
            // enqueue has no external callbacks; the queue never borrows us.
            std::lock_guard lock(mutex);job->state["status"]=enumName(result.status);job->state["result"]=toJson(result);
            if(job->state.contains("request_key")&&!job->state.contains("initial_result")){job->state["initial_result"]=toJson(result);job->state["initial_status"]=enumName(result.status);}
                job->state["duration_ms"]=double(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-started).count());
            const auto destination=owner(*job),id=job->state["agentId"].text();write(*job);
            if(options.completionNotifications&&job->state["background"].flag()) {
                const ii::json::Object notice{{"agentId",id},{"status",enumName(result.status)},{"session_id",result.sessionId},
                    {"text",result.text.substr(0,16000)},{"error_code",iiLocalLLM::enumName(result.errorCode)},{"error_message",result.errorMessage}};
                const auto queued=notifications.enqueue(destination,{{"kind","notification"},{"priority","later"},
                    {"text","Subagent execution finished. Inspect AgentOutput for the full recorded result.\n"+std::string(ii::json::serialize(notice))}});
                auto receipts=notificationRefs(*job);receipts.push_back(ii::json::Object{{"id",queued["input"].object()["id"]},{"owner",destination}});
                job->state["notification_refs"]=pendingRefs(receipts);
                job->state["notification_id"]=queued["input"].object()["id"];job->state["notification_owner"]=destination;write(*job);
            }
        } catch(const std::exception& error) {std::lock_guard lock(mutex);job->state["delivery_error"]=std::string(error.what());}
        {std::lock_guard lock(mutex);
            if(job->state.contains("delivery_error")) {result.status=RunStatus::Failed;result.errorCode=ErrorCode::StorageFailure;result.errorMessage=job->state["delivery_error"].text();}
            job->outcome=std::move(result);job->done=true;}changed.notify_all();
    }
};
Subagents::Subagents(std::shared_ptr<Model> m,std::shared_ptr<ToolRegistry> r,std::shared_ptr<const PermissionPolicy> p,EngineOptions e,SubagentOptions o)
    :d(std::make_unique<Impl>(std::move(m),std::move(r),std::move(p),std::move(e),std::move(o))){}
Subagents::~Subagents(){close();}
void Subagents::close(){ {std::lock_guard lock(d->mutex);d->stopping=true;for(const auto& [_,job]:d->jobs) if(!job->done)job->token.cancel();}work::finish(*d->pool); }
ToolResult Subagents::run(const ToolContext& context,const ii::json::Object& args) {
    return runImpl(context,args,nullptr,nullptr);
}
SkillForkResult Subagents::runSkill(const SkillForkRequest& request,const ToolContext& context) {
    const auto& prompt=request.prompt;const auto metadata=prompt.metadata["iilocal.skill"].object();
    require(prompt.role==MessageRole::User && prompt.toolCalls.empty() && prompt.toolCallId.empty()
        && metadata["format_version"]==1 && metadata["context"]=="fork" && metadata["unsupported_features"].array().empty(),"Invalid forked skill snapshot");
    require(request.maxTurns>=1 && request.maxTurns<=10000,"Invalid forked skill turn limit");
    ii::json::Object args{{"prompt",prompt.text},{"description","Skill: "+metadata["name"].text()}};
    if(!metadata["agent"].text().empty())args["subagent_type"]=metadata["agent"];
    const auto model=metadata["model"].text();
    if(!model.empty())args["model"]=model=="inherit"&&context.sessionSnapshot?context.sessionSnapshot->model:model;
    SkillForkResult result;const auto output=runImpl(context,args,&request,&result.result);result.execution=output.data;return result;
}
ToolResult Subagents::runImpl(const ToolContext& context,const ii::json::Object& args,const SkillForkRequest* skill,RunResult* outcome) {
    context.cancellation.throwIfCancelled();
    const std::set<std::string> fields{"prompt","description","subagent_type","model","run_in_background","resume","fork_context","max_turns","idempotency_key"};
    for(auto it=args.begin();it!=args.end();++it) require(fields.contains(it->first),"Unknown subagent argument: "+it->first);
    for(const auto& key:{"prompt","description","subagent_type","model","resume","idempotency_key"}) if(args.contains(key)) require(args[key].is_text(),"Subagent text field must be a string");
    for(const auto& key:{"run_in_background","fork_context"}) if(args.contains(key)) require(args[key].is_boolean(),"Subagent flag must be boolean");
    require(!ii::core::trim_ascii(args["prompt"].text()).empty() && args["prompt"].text().size()<=d->parent.maxInputCharacters
        && args["description"].text().size()<=512,"Invalid subagent prompt or description");
    require(context.sessionSnapshot && context.sessionSnapshot->id==context.sessionId
        && context.sessionSnapshot->workingDirectory==d->options.workingDirectory && context.workingDirectory==d->options.workingDirectory,"Missing or mismatched subagent parent context");
    const auto parent=d->parentStore.metadata(context.sessionId);
    require(parent.model==context.sessionSnapshot->model && parent.workingDirectory==d->options.workingDirectory,"Subagent parent identity mismatch");
    bool background=args["run_in_background"].flag();const bool fork=args["fork_context"].flag();
    const auto resume=args["resume"].text();std::shared_ptr<Impl::Job> job;SubagentDefinition definition;RunRequest request;std::string id;
    const auto explicitKey=args["idempotency_key"].text();
    require(!args.contains("idempotency_key")||(!explicitKey.empty()&&explicitKey.size()<=128&&!explicitKey.contains('\0')&&resume.empty()),"idempotency_key is a nonempty new-child key of at most 128 characters; resume starts another invocation");
    auto identity=args;identity.erase("idempotency_key");
    if(skill&&!skill->prompt.content.empty())identity["content"]=skill->prompt.content;
    const auto fingerprint=std::string(iiFileProvider::native::sha256(ii::json::serialize(identity)));
    const auto requestKey=!explicitKey.empty()?"explicit:"+explicitKey:!skill&&d->options.deduplicateRequests&&resume.empty()&&!context.runId.empty()?"run:"+context.runId+":"+fingerprint:std::string();
    const auto catalog=profiles(context.cancellation);
    const auto configureRequest=[&]{
        request.permissionRequests=context.permissionRequests;
        const int cap=std::min(d->options.maxTurns,definition.maxTurns);
        if(args.contains("max_turns")) require(args["max_turns"].is_number() && args["max_turns"].number()==std::floor(args["max_turns"].number()) && args["max_turns"].number()>=1 && args["max_turns"].number()<=cap,"Invalid subagent turn limit");
        request.prompt=args["prompt"].text();request.maxTurns=args["max_turns"].int32(cap);
        require(definition.unsupportedFeatures.empty()&&definition.permissionMode!="auto","Unsupported agent profile execution features: "+ii::core::join_fields(definition.unsupportedFeatures, ", "),ErrorCode::RuntimeUnavailable);
        checkProfile(definition);background|=definition.background;
        if(skill) background=false; // Forked commands synchronously return the observed result.
        if(resume.empty()&&!definition.initialPrompt.empty()) request.prompt=definition.initialPrompt+"\n\n"+request.prompt;
        if(fork) request.prompt="You are the delegated child. The earlier conversation belongs to the parent. Work directly on the task below with your available tools and report your own observed result.\n\n"+request.prompt;
        require(request.prompt.size()<=d->parent.maxInputCharacters,"Expanded subagent prompt exceeds input limit",ErrorCode::ResourceLimit);
        request.generation=d->options.generation;
        request.allowedTools=parsePermissionRules(context.allowedTools);
        if(skill) {
            request.generation=skill->generation;request.maxTurns=std::min(request.maxTurns,skill->maxTurns);
            request.contextPaths=skill->contextPaths;request.promptMetadata=skill->prompt.metadata;
            request.content=skill->prompt.content;
            request.allowedTools.append_range(detail::skillAllowedTools(skill->prompt));request.allowedTools=parsePermissionRules(request.allowedTools);
        }
    };
    {
        std::lock_guard lock(d->mutex);require(!d->stopping,"Subagent host is closing",ErrorCode::ShuttingDown);
        if(!requestKey.empty())for(const auto& [_,existing]:d->jobs)if(d->owner(*existing)==context.sessionId&&existing->state["request_key"]==requestKey){
            require(existing->state["request_fingerprint"]==fingerprint,"Idempotency key already belongs to a different child request",ErrorCode::AlreadyExists);
            auto reused=existing->state;const bool initialFinished=reused.contains("initial_result");
            if(initialFinished){reused["result"]=reused["initial_result"];reused["status"]=reused["initial_status"];}
            const bool finished=initialFinished||existing->done;reused["execution_phase"]=existing->state["status"];reused["finished"]=finished;
            reused["retrieval_status"]=finished?"success":"pending";reused["reused"]=true;
            if(!finished)reused["status"]="async_launched";
            return {finished?"Existing child result reused. No new execution was started.\n"+reused["result"].object()["text"].text():"Existing child execution is still pending. No new execution was started.",
                publicState(reused),finished&&(reused["status"]!="completed"||reused.contains("delivery_error"))};
        }
        int active=0;for(const auto& [_,item]:d->jobs)active+=!item->done;
        require(active<d->options.maxConcurrent,"Subagent concurrency limit reached",ErrorCode::QueueFull);
        if(!resume.empty()) {
            require(!fork&&!args.contains("subagent_type")&&!args.contains("model"),"Resume cannot replace context, profile or model");
            job=d->owned(context.sessionId,resume);require(job->done&&!job->awaitingForeground,"Subagent is already active or returning its result",ErrorCode::ModelInUse);
            definition=catalog.find(job->state["agent_type"].text());request.sessionId=job->state["session_id"].text();
            configureRequest();
        } else {
            require(int(d->jobs.size())<d->options.maxRecords,"Subagent record limit reached",ErrorCode::ResourceLimit);
            std::string selected=args["subagent_type"].text("general-purpose");
            if(skill) {
                const auto exists=[&](const std::string& name) {
                    for(const auto& p:catalog.profiles)if(p.name==name)return true;
                    // A malformed higher-priority profile must not silently fall back.
                    for(const auto& v:catalog.failedFiles) {
                        const auto f=v.object();
                        require(f["name"]!=name && iiFileProvider::fsio::PathInfo(f["path"].text()).stem()!=name,
                            "Requested skill agent profile is invalid: "+name,ErrorCode::RuntimeUnavailable);
                    }
                    return false;
                };
                if(!exists(selected)) {
                    selected="general-purpose";
                    if(!exists(selected)) {require(!catalog.profiles.empty(),"No agent is available for forked skill",ErrorCode::RuntimeUnavailable);selected=catalog.profiles.front().name;}
                }
            }
            definition=catalog.find(selected);job=std::make_shared<Impl::Job>();
            configureRequest();
            const auto requestedModel=args["model"].text(definition.model.empty()?parent.model:definition.model);
            const auto model=agent_text::lookup(d->options.modelAliases,requestedModel,requestedModel);
            require(d->modelAllowed(model,parent.model,definition),"Subagent model override is not authorized by the host");
            Session seed=fork?*context.sessionSnapshot:Session{};seed.model=model;seed.workingDirectory=parent.workingDirectory;
            seed.systemPrompt=fork?context.sessionSnapshot->systemPrompt:definition.systemPrompt;
            if(!fork && seed.systemPrompt.empty()) seed.systemPrompt="Perform the delegated task using the available tools and report the observed result.";
            if(fork) {
                for(const auto& call:pendingToolCalls(seed.messages)) seed.messages.push_back({uuid(),MessageRole::Tool,"Parent operation is still pending. This child has not executed it.",{},call.id,true,{{"parent_pending",true}}});
            }
            const auto child=d->children.createFromSnapshot(std::move(seed),[&](const std::string& childId,std::vector<Message>& messages){
            std::ptrdiff_t skillCharacters=0;
            for(const auto& skill:definition.skills) {
                auto message=loadSkill(parent.workingDirectory,skill,{},childId,SkillInvocationSource::Model,d->parent.skills,context.cancellation);
                skillCharacters+=message.text.size();require(skillCharacters<=d->parent.maxInputCharacters,"Preloaded agent skills exceed input limit",ErrorCode::ResourceLimit);
                auto metadata=message.metadata["iilocal.skill"].object();metadata["agent_profile"]=definition.name;message.metadata["iilocal.skill"]=metadata;
                messages.push_back(std::move(message));
            }
            },fork?context.artifactsDirectory:std::string{});request.sessionId=child.id;
            job->state={{"schema","iisacc.subagent/1"},{"agentId","agent-"+uuid()},{"parent_session_id",parent.id},{"session_id",child.id},
                {"agent_type",definition.name},{"profile",profileJson(definition)},{"model",model},{"fork_context",fork},{"created_at",ii::core::iso_utc(ii::core::unix_millis(std::chrono::system_clock::now()))}};
            if(skill)job->state["skill"]=skill->prompt.metadata["iilocal.skill"];
            if(!requestKey.empty()){job->state["request_key"]=requestKey;job->state["request_fingerprint"]=fingerprint;}
        }
        const auto model=job->state["model"].text();require(d->modelAllowed(model,parent.model,definition),"Resumed subagent model is no longer authorized");
        Impl::Job accepted;accepted.state=job->state;
        accepted.state["parent_plan_mode"]=accepted.state["parent_plan_mode"].flag()||context.planModeActive||context.permissionMode==PermissionMode::Plan;
        if(!context.plansDirectory.empty())accepted.state["parent_plans_directory"]=context.plansDirectory;
        accepted.state["status"]="queued";accepted.state["prompt"]=request.prompt;accepted.state["description"]=args["description"].text(job->state["description"].text());
        accepted.state["background"]=background;accepted.state["tool_uses"]=0;
        accepted.state["parent_run_id"]=context.runId;accepted.state["parent_procedure_id"]=context.procedureId;
        accepted.state["notification_refs"]=d->pendingRefs(Impl::notificationRefs(accepted));
        for(const auto& key:{"result","notification_id","notification_owner","notification_transfer_error","delivery_error","error","duration_ms"})accepted.state.erase(key);
        try {d->policy->inheritSession(context,{request.sessionId,{},d->options.workingDirectory});d->write(accepted);}catch(...) {
            if(resume.empty()) {
                try {d->policy->forgetSession({request.sessionId,{},d->options.workingDirectory});}catch(...) {}
                const auto directory=iiFileProvider::fsio::PathInfo(d->options.stateDirectory).join("sessions/"+request.sessionId);
                agent_files::removeOwned(directory);
            }
            throw;
        }
        job->state=std::move(accepted.state);job->token=background?CancellationToken{}:CancellationToken::linkedTo(context.cancellation);job->done=false;
        job->procedures=context.procedures?context.procedures:d->parent.procedures;
        job->procedureOwner=context.procedureOwnerSessionId.empty()?context.sessionId:context.procedureOwnerSessionId;
        job->awaitingForeground=!background;
        id=job->state["agentId"].text();d->jobs[id]=job;
        try{work::submit(*d->pool,[impl=d.get(),job,request,definition,progress=background?std::function<void(const ii::json::Object&)>{}:context.progress]{impl->execute(job,request,definition,progress);});}catch(...){d->jobs.erase(id);throw;}
    }
    if(background) return {"Subagent accepted for background execution.",{{"status","async_launched"},{"agentId",id},{"session_id",request.sessionId},{"finished",false},{"reused",false},{"execution_phase","queued"}}};
    // A foreground progress callback borrows its parent's event lifetime. Keep
    // waiting after requesting cancellation until the cooperative worker joins.
    ii::json::Object result;
    {std::unique_lock lock(d->mutex);d->changed.wait(lock,[&]{return job->done;});
        result=job->state;result["finished"]=true;result["retrieval_status"]="success";result["reused"]=false;result["execution_phase"]=result["status"];
        if(outcome)*outcome=job->outcome;job->awaitingForeground=false;}
    const auto response=result["result"].object()["text"].text();
    const auto text=result["status"]=="completed" ? "Child agent completed. The final response is already available below; use it directly without polling AgentOutput for this completed invocation.\n\n"+response
        : "Child agent ended with status "+result["status"].text()+".\n"+response;
    return {text,publicState(result),(result["status"]!="completed"&&result["status"]!="deferred")||result.contains("delivery_error")};
}
ii::json::Object Subagents::output(const std::string& parent,const std::string& id,bool block,int timeoutMs,const CancellationToken& token) const {
    require(timeoutMs>=0&&timeoutMs<=86401000,"Invalid subagent output timeout");token.throwIfCancelled();
    std::unique_lock lock(d->mutex);const auto job=d->owned(parent,id);const auto end=Clock::now()+std::chrono::milliseconds(timeoutMs);
    while(block&&!job->done&&Clock::now()<end){token.throwIfCancelled();d->changed.wait_for(lock,5ms);}
    // A trusted transfer can occur while a direct C++ output wait is asleep.
    (void)d->owned(parent,id);
    auto result=job->state;result["owner_session_id"]=d->owner(*job);result["finished"]=job->done;result["retrieval_status"]=job->done?"success":block?"timeout":"not_ready";return result;
}
ii::json::Object Subagents::stop(const std::string& parent,const std::string& id,const CancellationToken& token) {
    token.throwIfCancelled();std::lock_guard lock(d->mutex);const auto job=d->owned(parent,id);if(!job->done)job->token.cancel();return {{"agentId",id},{"stop_requested",!job->done},{"status",job->state["status"]}};
}
ii::json::Array Subagents::list(const std::string& parent) const {
    std::lock_guard lock(d->mutex);ii::json::Array items;
    for(const auto& [id,job]:d->jobs) if(d->owner(*job)==parent) items.push_back(ii::json::Object{{"agentId",id},{"agent_type",job->state["agent_type"]},
        {"status",job->state["status"]},{"description",job->state["description"]},{"session_id",job->state["session_id"]},{"model",job->state["model"]},{"finished",job->done}});
    return items;
}
ii::json::Array Subagents::transferSession(const std::string& from,const std::string& to,const CancellationToken& token) {
    token.throwIfCancelled();require(from!=to,"A background transfer requires a new session");
    const auto source=d->parentStore.metadata(from),target=d->parentStore.metadata(to);
    require(source.workingDirectory==d->options.workingDirectory&&target.workingDirectory==d->options.workingDirectory,"Background transfer crosses workspaces",ErrorCode::NotFound);
    std::lock_guard transfer(d->transferring);std::vector<std::string> ids;std::vector<std::shared_ptr<Impl::Job>> jobs;
    {std::lock_guard lock(d->mutex);require(!d->stopping,"Subagent host is shutting down",ErrorCode::ShuttingDown);
    for(const auto& [id,job]:d->jobs) {
        const auto owner=d->owner(*job);bool retry=false;
        for(const auto& value:Impl::notificationRefs(*job))retry|=value.object()["owner"]==from;
        if(job->state["background"].flag() && (owner==from||(owner==to&&retry))){ids.push_back(id);jobs.push_back(job);}
    }
    }
    // Recover any earlier destination before advancing ownership again. Otherwise
    // a second clear after a partial first transfer could orphan a queued notice.
    for(const auto& job:jobs)d->moveNotification(*job);
    {std::lock_guard lock(d->mutex);token.throwIfCancelled();require(!d->stopping,"Subagent host is shutting down",ErrorCode::ShuttingDown);d->owners->transfer(ids,to);}
    // After the ownership commit, finish acknowledgement independently of caller
    // cancellation. Queue errors leave the stable notice at source for retry.
    for(const auto& job:jobs)try {d->moveNotification(*job);}
        catch(const std::exception& error){std::lock_guard lock(d->mutex);job->state["notification_transfer_error"]=std::string(error.what());throw;}
    d->changed.notify_all();return ii::json::string_array(ids);
}
AgentProfileCatalog Subagents::profiles(const CancellationToken& token) const {
    return discoverAgentProfiles(d->options.workingDirectory,d->options.profiles,d->options.definitions,token);
}
std::vector<Tool> Subagents::tools(std::shared_ptr<Subagents> owner) {return makeTools(std::move(owner),true);}
void Subagents::attach(EngineOptions& options,std::shared_ptr<Subagents> owner) {
    require(bool(owner),"Missing subagent owner");
    options.additionalTools.append_range(makeTools(owner,false));
    options.forkedSkill=[owner](const SkillForkRequest& request,const ToolContext& context){return owner->runSkill(request,context);};
    options.additionalToolsProvider=[owner,previous=options.additionalToolsProvider]{
        auto tools=previous?previous():std::vector<Tool>{};auto live=makeTools(owner,true);
        std::erase_if(live, [](const Tool& t){return t.definition.name!="Agent";});tools.append_range(live);return tools;
    };
}
std::vector<Tool> Subagents::makeTools(std::shared_ptr<Subagents> owner,bool includeAgent) {
    require(bool(owner),"Missing subagent owner");std::vector<Tool> tools;
    const ii::json::Object text{{"type","string"},{"minLength",1},{"maxLength",1048576}},id{{"type","string"},{"minLength",1},{"maxLength",128}};
    if(includeAgent) {
    ii::json::Array types;std::string descriptions;ii::json::Object discoveryError;
    try {
        for(const auto& p:owner->profiles().profiles)if(p.unsupportedFeatures.empty()){types.push_back(p.name);descriptions+=p.name+": "+p.description+'\n';}
    }catch(const Error& error) {
        discoveryError={{"code",iiLocalLLM::enumName(error.code())},{"message",std::string(error.what())}};
        descriptions="Profile discovery failed. AgentProfiles reports the failure; existing child state controls remain available.";
    }
    Tool agent;agent.definition.name="Agent";agent.definition.description="Delegate a task to a separate local agent conversation. A foreground status of completed already includes the final response; use it directly without polling. Only async_launched means background work is pending; use AgentOutput to wait or AgentStop to cancel it. Child agents cannot delegate again.\n"+descriptions;
    agent.definition.concurrencySafe=true;agent.definition.metadata={{"source","builtin.subagent"}};
    if(!discoveryError.empty())agent.definition.metadata["profile_discovery_error"]=discoveryError;
    agent.definition.inputSchema={{"type","object"},{"additionalProperties",false},{"required",ii::json::Array{"prompt"}},{"properties",ii::json::Object{
        {"prompt",text},{"description",ii::json::Object{{"type","string"},{"maxLength",512}}},{"subagent_type",ii::json::Object{{"type","string"},{"enum",types}}},
        {"model",ii::json::Object{{"type","string"},{"maxLength",256}}},{"run_in_background",ii::json::Object{{"type","boolean"}}},
        {"fork_context",ii::json::Object{{"type","boolean"}}},{"resume",id},{"idempotency_key",ii::json::Object{{"type","string"},{"minLength",1},{"maxLength",128}}},{"max_turns",ii::json::Object{{"type","integer"},{"minimum",1},{"maximum",owner->d->options.maxTurns}}}}}};
    agent.execute=[owner](const auto& args,const auto& context){return owner->run(context,args);};tools.push_back(std::move(agent));
    }
    for(const std::string name:{"AgentOutput","AgentStop","AgentList","AgentProfiles"}) {
        Tool tool;tool.definition.name=name;tool.definition.readOnly=name!="AgentStop";tool.definition.concurrencySafe=true;tool.definition.metadata={{"source","builtin.subagent"}};
        tool.definition.description=name=="AgentOutput"?"Inspect or wait for a pending child agent. retrieval_status success and finished true mean the recorded result is final; read it and stop polling that invocation.":name=="AgentStop"?"Request cancellation of a child agent.":name=="AgentProfiles"?"Discover current agent profile metadata, provenance, shadowed definitions and unsupported fields. Profile prompts are excluded.":"List this conversation's child agents.";
        const bool needsId=name=="AgentOutput"||name=="AgentStop";
        ii::json::Object props;if(needsId)props["agent_id"]=id;
        if(name=="AgentOutput"){props["block"]=ii::json::Object{{"type","boolean"}};props["timeout_ms"]=ii::json::Object{{"type","integer"},{"minimum",0},{"maximum",60000}};}
        tool.definition.inputSchema={{"type","object"},{"additionalProperties",false},{"properties",props}};if(needsId)tool.definition.inputSchema["required"]=ii::json::Array{"agent_id"};
        if(name=="AgentList")tool.transferSession=[owner](const auto& from,const auto& to,const auto& token){return owner->transferSession(from,to,token);};
        tool.execute=[owner,name](const auto& args,const auto& context){ii::json::Object result;
            if(name=="AgentProfiles")result=owner->profiles(context.cancellation).toJson();
            else if(name=="AgentList")result={{"agents",owner->list(context.sessionId)}};
            else if(name=="AgentStop")result=owner->stop(context.sessionId,args["agent_id"].text(),context.cancellation);
            else result=publicState(owner->output(context.sessionId,args["agent_id"].text(),args["block"].flag(),args["timeout_ms"].int32(30000),context.cancellation));
            const auto text=name=="AgentOutput" && result["finished"].flag()
                ? "Child agent reached final status "+result["status"].text()+". This result is final for the invocation; do not poll again.\n\n"+result["result"].object()["text"].text()
                : std::string("Subagent execution state");
            return ToolResult{text,result};};tools.push_back(std::move(tool));
    }
    return tools;
}
}
