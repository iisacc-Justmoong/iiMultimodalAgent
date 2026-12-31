#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <vector>
#include <set>
#include <memory>
#include <AgentFiles.h>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/PlanMode.h>
#include <chrono>
#include <map>
#include <mutex>
#include <shared_mutex>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool value,const std::string& message,ErrorCode code=ErrorCode::InvalidArgument) {
    if(!value)throw Error(code,message);
}
std::string owner(const ToolContext& c){return c.planningSessionId.empty()?c.sessionId:c.planningSessionId;}
std::string digest(const std::string& bytes){return std::string(iiFileProvider::native::sha256(bytes));}
std::string stateTag(const ii::json::Object& value) {
    return value["phase"].text()+":"+std::to_string(value["revision"].int32())+":"+(value["approval_current"].flag()?"current":"unapproved");
}
void regular(const std::string& path,bool directory=false) {
    const iiFileProvider::fsio::PathInfo file(path);require(!file.linked(),"Plan path must not be a symlink");
    if(file.exists())require(directory?file.directory():file.regular(),"Plan path has an invalid file type");
}
std::string text(const std::string& bytes) {
    const std::string value=bytes;const bool decodeInvalid=!ii::core::valid_utf8(value);
    require(!decodeInvalid&&!value.contains('\0'),"Plan must be UTF-8 text without NUL");return value;
}
ii::json::Object schema(ii::json::Object properties={}) {
    return {{"type","object"},{"properties",properties},{"additionalProperties",false}};
}
}
class PlanMode::Impl {
public:
    std::string directory;int maxBytes;
    std::mutex executionMutex;
    std::map<std::string,std::weak_ptr<std::shared_timed_mutex>> executions;
    std::shared_ptr<std::shared_timed_mutex> execution(const std::string& id) {
        std::lock_guard guard(executionMutex);
        for(auto i=executions.begin();i!=executions.end();)if(i->second.expired())i=executions.erase(i);else ++i;
        auto& entry=executions[id];auto value=entry.lock();if(!value){value=std::make_shared<std::shared_timed_mutex>();entry=value;}return value;
    }
    Impl(std::string path,int max):maxBytes(max) {
        require(!path.empty()&&max>=1024&&max<=262144,"Invalid planning configuration");
        const auto absolute=iiFileProvider::fsio::PathInfo(path).absolute();regular(absolute,true);
        require(iiFileProvider::fsio::ensureDirectory(absolute),"Cannot create plan directory",ErrorCode::StorageFailure);
        directory=iiFileProvider::fsio::PathInfo(absolute).canonical();require(!directory.empty(),"Cannot resolve plan directory");
    }
    std::string session(const std::string& id) const {
        static const agent_text::Pattern valid("\\A[A-Za-z0-9_-]{1,128}\\z");
        require(valid.search(id).matched(),"Invalid plan session ID");
        regular(directory,true);require(iiFileProvider::fsio::PathInfo(directory).canonical()==directory,"Plan directory changed");
        const auto result=iiFileProvider::fsio::PathInfo(directory).join(id);regular(result,true);return result;
    }
    std::unique_ptr<iiFileProvider::native::FileLease> lock(const std::string& id,const CancellationToken& token,bool create) const {
        const auto path=session(id);token.throwIfCancelled();
        if(!iiFileProvider::fsio::PathInfo(path).exists()) {
            if(!create)return {};
            require(iiFileProvider::fsio::ensureDirectory(path),"Cannot create session plan directory",ErrorCode::StorageFailure);
            (void)session(id);
        }
        const auto name=path+"/lock";regular(name);
        auto value=std::make_unique<iiFileProvider::native::FileLease>(name);
        const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while(!agent_files::acquireFor(*value,10)) {
            token.throwIfCancelled();require(std::chrono::steady_clock::now()<until,"Plan state is busy",ErrorCode::ModelInUse);
        }
        (void)session(id);token.throwIfCancelled();return value;
    }
    std::string read(const std::string& path,int limit) const {
        regular(path);iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openRead(file,filePathForIO),"Cannot read plan file",ErrorCode::StorageFailure);
        const auto bytes=agent_files::read(file,limit+1);require(bytes.size()<=limit,"Plan file exceeds limit",ErrorCode::ResourceLimit);
        require(!file.failed(),"Cannot read plan file",ErrorCode::StorageFailure);return bytes;
    }
    void write(const std::string& id,const std::string& name,const std::string& bytes) const {
        const auto path=session(id)+"/"+name;regular(path);
        iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(path);require(agent_files::stage(file,filePathForSave)&&agent_files::write(file.device(),bytes)==bytes.size()&&file.commit().succeeded,
            "Cannot save plan file",ErrorCode::StorageFailure);
    }
    ii::json::Object state(const std::string& id) const {
        const auto path=session(id)+"/state.json";regular(path);
        if(!iiFileProvider::fsio::PathInfo(path).exists())return {{"schema","iisacc.plan/1"},{"session_id",id},{"phase","inactive"},{"revision",0}};
        const auto document=ii::json::read_document(read(path,4096)).value_or(ii::json::Item{});auto result=document.object();
        const auto revision=result["revision"].number(-1);
        require(document.is_object()&&result["schema"]=="iisacc.plan/1"
            &&result["session_id"]==id&&std::set<std::string>{"planning","approved"}.contains(result["phase"].text())
            &&revision>=1&&revision<=1000000000&&revision==int(revision)
            &&std::set<std::string>{"default","acceptEdits","dontAsk","bypassPermissions","plan","unknown"}.contains(result["base_mode"].text()),
            "Invalid persisted plan state",ErrorCode::StorageFailure);
        if(result["phase"]=="approved")require(agent_text::Pattern("\\A[0-9a-f]{64}\\z").search(result["approved_sha256"].text()).matched(),
            "Invalid plan approval digest",ErrorCode::StorageFailure);
        return result;
    }
    ii::json::Object snapshot(const std::string& id) const {
        auto value=state(id);const auto path=session(id)+"/plan.md";regular(path);
        const bool exists=iiFileProvider::fsio::PathInfo(path).exists();const auto bytes=exists?read(path,maxBytes):std::string{};
        value["plan_file_path"]=path;value["plan"]=exists?ii::json::Item(text(bytes)):ii::json::Item(nullptr);
        value["plan_sha256"]=digest(bytes);value["file_exists"]=exists;value["max_plan_bytes"]=maxBytes;
        value["approval_current"]=value["phase"]=="approved"&&value["approved_sha256"]==value["plan_sha256"]
            &&value["approved_file_exists"]==value["file_exists"];
        return value;
    }
    ii::json::Object status(const std::string& id,const CancellationToken& token) const {
        const auto guard=lock(id,token,false);return snapshot(id);
    }
    void save(const std::string& id,const ii::json::Object& value) const {write(id,"state.json",ii::json::serialize(value));}
    void unchanged(const ii::json::Object& current,const ii::json::Object& reviewed) const {
        require(current["session_id"]==reviewed["session_id"]&&current["revision"]==reviewed["revision"]
            &&current["phase"]=="planning"&&current["plan_sha256"]==reviewed["plan_sha256"]&&current["file_exists"]==reviewed["file_exists"],
            "Plan changed during review; read the plan and request approval again");
    }
};
PlanMode::PlanMode(std::string directory,int max):d(std::make_shared<Impl>(std::move(directory),max)){}
ii::json::Object PlanMode::status(const std::string& id,const CancellationToken& token) const {return d->status(id,token);}
ToolContext PlanMode::scope(ToolContext c,const PermissionPolicy& policy) const {
    const auto id=owner(c);if(id.empty())return c;
    const auto value=status(id,c.cancellation);c.plansDirectory=d->directory;c.planFilePath=value["plan_file_path"].text();c.maxPlanBytes=d->maxBytes;
    c.planningState=stateTag(value);
    const auto base=policy.describe(c)["mode"].text("unknown");
    c.planModeActive=value["phase"]=="planning"||base=="plan";
    if(value["phase"]=="approved") {
        if(!value["approval_current"].flag())c.planModeActive=true;
        // A host that initially selected plan mode returns to default after
        // approval. Live non-plan settings and explicit invocation scopes win.
        if(value["approval_current"].flag()&&value["base_mode"]=="plan"&&base=="plan"&&!c.permissionMode) {
            c.permissionMode=PermissionMode::Default;c.planModeActive=false;
        }
    }
    if(c.planModeActive&&!c.permissionMode)c.permissionMode=PermissionMode::Plan;
    return c;
}
ToolResult PlanMode::execute(const ToolContext& c,const ToolDefinition& definition,const std::function<ToolResult()>& call) const {
    const auto id=owner(c);if(id.empty())return call();
    // These MCP wrappers delegate into the same owner's Engine, which fences
    // its actual tools. Holding a parent read lease would trap Enter/Exit there.
    if(!c.planningSessionId.empty()&&c.sessionId!=id&&std::set<std::string>{"builtin.task","builtin.agent.control",
        "builtin.subagent.run","builtin.subagent.control","builtin.session.control","builtin.input.control"}.contains(definition.metadata["source"].text()))return call();
    const auto mutex=d->execution(id);
    std::shared_lock shared(*mutex,std::defer_lock);std::unique_lock exclusive(*mutex,std::defer_lock);
    const bool transition=definition.metadata["source"]=="builtin.plan";
    if(transition){while(!exclusive.try_lock_for(std::chrono::milliseconds(10)))c.cancellation.throwIfCancelled();}
    else {while(!shared.try_lock_for(std::chrono::milliseconds(10)))c.cancellation.throwIfCancelled();}
    c.cancellation.throwIfCancelled();require(stateTag(status(id,c.cancellation))==c.planningState,"Planning state changed before execution; retry the tool");
    return call();
}
std::vector<Tool> PlanMode::tools(std::shared_ptr<const PermissionPolicy> policy,bool deferred) const {
    require(bool(policy),"Planning requires a host policy");std::vector<Tool> result;
    Tool enter;enter.definition={"EnterPlanMode","Begin a session-owned implementation plan. Explore with read-only tools, edit only the returned plan file, then request ExitPlanMode to review it.",schema(),{},true,false,false,deferred,{{"source","builtin.plan"}}};
    enter.execute=[state=d,policy](const ii::json::Object&,const ToolContext& c) {
        require(!c.verificationAgent,"Verification agents cannot enter plan mode");const auto id=owner(c);
        const auto guard=state->lock(id,c.cancellation,true);auto value=state->state(id);
        if(value["phase"]!="planning") {
            const auto revision=value["revision"].int32();require(revision<1000000000,"Plan revision limit reached",ErrorCode::ResourceLimit);
            auto baseContext=c;baseContext.permissionMode.reset();
            const auto base=policy->describe(baseContext)["mode"].text("unknown");
            value={{"schema","iisacc.plan/1"},{"session_id",id},{"phase","planning"},{"revision",revision+1},{"base_mode",base}};
            c.cancellation.throwIfCancelled();state->save(id,value);
        }
        const auto snapshot=state->snapshot(id);
        return ToolResult{"Planning is active. Use Read, Write or Edit on your plan file: "+snapshot["plan_file_path"].text()
            +". Other file changes and external commands are blocked. Request ExitPlanMode when the plan is ready for review.",snapshot};
    };result.push_back(std::move(enter));
    Tool leave;leave.definition={"ExitPlanMode","Request host review of the current plan file. The permission preview contains its text and SHA-256. allowedPrompts describes requested Bash actions; it does not grant command permissions.",
        schema({{"allowedPrompts",ii::json::Object{{"type","array"},{"maxItems",32},{"items",ii::json::Object{{"type","object"},{"additionalProperties",false},
            {"properties",ii::json::Object{{"tool",ii::json::Object{{"type","string"},{"enum",ii::json::Array{"Bash"}}}},{"prompt",ii::json::Object{{"type","string"},{"minLength",1},{"maxLength",1024}}}}},{"required",ii::json::Array{"tool","prompt"}}}}}},
            {"plan",ii::json::Object{{"type","string"},{"maxLength",d->maxBytes},{"description","Reserved for a trusted permission response editing the reviewed plan; not valid in an initial tool call."}}}}),{},false,false,false,deferred,{{"source","builtin.plan"}}};
    leave.requiresPermission=true;
    leave.validate=[](const ii::json::Object& args,const ToolContext& c) {
        require(!c.verificationAgent,"Verification agents cannot exit plan mode");
        require(!args.contains("plan")||!c.approvedToolPreview["plan"].object().empty(),"Only the host's permission response may edit a reviewed plan");
    };
    leave.prepare=[state=d,definition=leave.definition](const ii::json::Object& args,const ToolContext& c) {
        const auto id=owner(c);auto reviewed=state->status(id,c.cancellation);
        require(reviewed["phase"]=="planning","Session is not in plan mode; enter planning before requesting review");
        const auto approved=c.approvedToolPreview["plan"].object();
        if(!approved.empty())state->unchanged(reviewed,approved);
        auto preview=definition;preview.metadata["plan"]=reviewed;preview.metadata["allowedPrompts"]=args.field("allowedPrompts").array();
        const auto edited=args.contains("plan")?std::optional<std::string>(args["plan"].text()):std::nullopt;
        if(edited)require(edited->size()<=state->maxBytes&&!edited->contains('\0'),"Edited plan exceeds limit or contains NUL");
        return PreparedTool{preview,[state,id,reviewed,edited,token=c.cancellation] {
            const auto guard=state->lock(id,token,false);const auto current=state->snapshot(id);state->unchanged(current,reviewed);
            token.throwIfCancelled();if(edited)state->write(id,"plan.md",*edited);
            const auto accepted=state->snapshot(id);auto value=state->state(id);
            value["phase"]="approved";value["approved_sha256"]=accepted["plan_sha256"];value["approved_file_exists"]=accepted["file_exists"];
            state->save(id,value);auto output=state->snapshot(id);output["plan_was_edited"]=bool(edited);
            return ToolResult{"The host approved the plan. Planning restrictions are lifted; existing host tool rules still apply.\n"+output["plan"].text(),output};
        }};
    };result.push_back(std::move(leave));return result;
}
void PlanMode::fork(const std::string& from,const std::string& to,const CancellationToken& token) const {
    require(from!=to,"Plan fork requires a new owner");const auto original=status(from,token);if(original["phase"]=="inactive")return;
    const auto guard=d->lock(to,token,true);require(d->state(to)["phase"]=="inactive","Target already has a plan");
    if(original["file_exists"].flag())d->write(to,"plan.md",original["plan"].text());
    d->save(to,{{"schema","iisacc.plan/1"},{"session_id",to},{"phase","planning"},{"revision",1},{"base_mode",original["base_mode"]}});
}
}
