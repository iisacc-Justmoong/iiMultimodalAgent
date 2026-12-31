#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <filesystem>
#include <memory>
#include <AgentText.h>
#include <AgentFiles.h>
#include <RequestId.h>
#include "native_link.h"
#include <iiMultimodalAgent/agent/FileCheckpoints.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include "CTestSupport.h"
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
std::string uuid(){return iiLocalLLM::detail::requestId();}
void write(const std::string& path,const std::string& bytes){iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(f,fPathForIO)||agent_files::write(f,bytes)!=bytes.size())throw std::runtime_error("Fixture write failed");}
std::string read(const std::string& path){iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openRead(f,fPathForIO))throw std::runtime_error("Fixture read failed");return agent_files::read(f,f.size());}
struct Fixture {
    agent_ctest::Workspace root;
    std::string work=root.join("work"),state=root.join("state"),path=work+"/file.txt";
    a::ToolContext context{uuid(),{},work};a::FileCheckpoints history{state};
    Fixture(){if(!iiFileProvider::fsio::ensureDirectory(work))throw std::runtime_error("Fixture mkdir failed");write(path,"original\r\n");}
    std::string checkpoint(){context.fileCheckpointId=uuid();history.checkpoint(context.fileCheckpointId,context);return context.fileCheckpointId;}
    void edit(const std::string& target,const std::string& bytes){std::optional<std::string> before;if(agent_ctest::exists(target))before=read(target);history.track(target,before,context);write(target,bytes);}
};
class EditModel:public a::Model {public:
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken&,const TextCallback&)override{
        const auto last=request.messages.back();
        if(last.role==a::MessageRole::User)return {{},{{uuid(),"Read",{{"path","file.txt"}}}}, {1,1}};
        if(last.role==a::MessageRole::Tool&&last.metadata["name"]=="Read")return {{},{{uuid(),"Write",{{"path","file.txt"},{"content","edited"}}}}, {1,1}};
        // Tool messages carry their call identity; find the last assistant tool.
        for(auto it=request.messages.crbegin();it!=request.messages.crend();++it)if(!it->toolCalls.empty()){
            if(it->toolCalls.back().name=="Read")return {{},{{uuid(),"Write",{{"path","file.txt"},{"content","edited"}}}}, {1,1}};break;}
        return {"DONE",{}, {1,1}};
    }
};
a::EngineOptions options(std::string state){a::EngineOptions o{.decision={.enabled=false}};o.sessionsDirectory=state;o.fileCheckpointsEnabled=true;o.skills.enabled=false;o.projectContext.enabled=false;o.toolSearch.enabled=false;o.compaction.automatic=false;return o;}
std::shared_ptr<a::ToolRegistry> tools(const std::string& path){auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,path);return registry;}
}
class FileCheckpointTests {
public:
 void restoresFirstVersionWithinATurnAndLaterVersionsAcrossTurns(){
    Fixture f;const auto original=read(f.path);const auto first=f.checkpoint();f.edit(f.path,"one");f.edit(f.path,"two");
    const auto second=f.checkpoint();f.edit(f.path,"three");
    const auto preview=f.history.rewind(first,true,f.context);CTEST_COMPARE(preview["filesChanged"].array().size(),1);CTEST_COMPARE(read(f.path),"three");
    a::FileCheckpoints resumed(f.state);CTEST_CHECK(resumed.rewind(first,false,f.context)["complete"].flag());CTEST_COMPARE(read(f.path),original);
    CTEST_CHECK(resumed.rewind(second,false,f.context)["complete"].flag());CTEST_COMPARE(read(f.path),"two");
    CTEST_CHECK(resumed.rewind(second,true,f.context)["filesChanged"].array().empty());
 }
 void lateTrackedFilesUseFirstBackupAndEmptyNewFilesAreDeleted(){
    Fixture f;const auto first=f.checkpoint();const auto second=f.checkpoint();const auto created=f.work+"/empty";
    f.edit(f.path,"modified");f.edit(created,{});
    const auto preview=f.history.rewind(first,true,f.context);CTEST_COMPARE(preview["filesChanged"].array().size(),2);
    const auto result=f.history.rewind(first,false,f.context);CTEST_CHECK(result["complete"].flag());CTEST_CHECK(!agent_ctest::exists(created));CTEST_COMPARE(read(f.path),"original\r\n");
    CTEST_CHECK(f.history.rewind(second,false,f.context)["complete"].flag());CTEST_CHECK(!agent_ctest::exists(created));
 }
 void deletedTrackedFilesAndPermissionsAreRestored(){
    Fixture f;CTEST_CHECK(iiFileProvider::fsio::setMode(f.path,std::filesystem::perms::owner_read|std::filesystem::perms::owner_write|std::filesystem::perms::owner_exec));
    const auto mode=iiFileProvider::fsio::PathInfo(f.path).permissions();const auto first=f.checkpoint();f.edit(f.path,"new");CTEST_CHECK(agent_ctest::remove(f.path));const auto deleted=f.checkpoint();
    CTEST_CHECK(f.history.rewind(first,false,f.context)["complete"].flag());CTEST_COMPARE(read(f.path),"original\r\n");CTEST_COMPARE(iiFileProvider::fsio::PathInfo(f.path).permissions(),mode);
    CTEST_CHECK(f.history.rewind(deleted,false,f.context)["complete"].flag());CTEST_CHECK(!agent_ctest::exists(f.path));
 }
 void preflightCorruptionAndChangedPreviewNeverOverwriteOtherFiles(){
    Fixture f;const auto first=f.checkpoint();f.edit(f.path,"new");const auto next=f.work+"/second";f.edit(next,"new file");
    const auto preview=f.history.rewind(first,true,f.context);write(f.path,"external");
    CTEST_THROWS(Error,f.history.rewind(first,false,f.context,preview["fingerprint"].text()));CTEST_COMPARE(read(next),"new file");CTEST_COMPARE(read(f.path),"external");
    const auto digest=std::string(iiFileProvider::native::sha256("original\r\n"));write(f.state+'/'+f.context.sessionId+'/'+digest+".blob","corrupt");
    CTEST_THROWS(Error,f.history.rewind(first,false,f.context));CTEST_COMPARE(read(next),"new file");
 }
 void rejectsSymlinksPrivateRootsForeignScopesAndTamperedManifest(){
    Fixture f;const auto first=f.checkpoint();f.edit(f.path,"new");
    auto denied=f.context;denied.protectedPaths={f.path};CTEST_THROWS(Error,f.history.rewind(first,false,denied));
    auto revision=f.context;revision.workspaceRevision=1;CTEST_THROWS(Error,f.history.rewind(first,false,revision));
    const auto outside=f.root.join("outside");write(outside,"outside");CTEST_CHECK(agent_ctest::remove(f.path));CTEST_CHECK(createNativeTestLink(outside,f.path));
    CTEST_THROWS(Error,f.history.rewind(first,false,f.context));CTEST_COMPARE(read(outside),"outside");
    const auto journal=f.state+'/'+f.context.sessionId+"/state.json";auto data=ii::json::read_document(read(journal)).value_or(ii::json::Item{}).object();data["snapshots"]=42;write(journal,ii::json::serialize(data));
    CTEST_THROWS(Error,f.history.list(f.context));
 }
 void retentionKeepsFirstBackupsAndBoundsSnapshotCount(){
    Fixture f;std::string retained;for(int i=0;i<104;++i){const auto id=f.checkpoint();if(i==4)retained=id;f.edit(f.path,std::to_string(i));}
    const auto list=f.history.list(f.context);CTEST_COMPARE(list["snapshots"].array().size(),100);CTEST_COMPARE(list["sequence"].int32(),104);
    CTEST_CHECK(f.history.rewind(retained,false,f.context)["complete"].flag());CTEST_COMPARE(read(f.path),"3");
    const auto blobs=iiFileProvider::fsio::PathInfo(f.state+'/'+f.context.sessionId).names({.suffix=".blob"});CTEST_CHECK(blobs.size()<=101);
 }
 void cancellationAndOversizeFailBeforeMutation(){
    Fixture f;const auto first=f.checkpoint();f.edit(f.path,"new");auto cancelled=f.context;cancelled.cancellation.cancel();
    CTEST_THROWS(Error,f.history.rewind(first,false,cancelled));CTEST_COMPARE(read(f.path),"new");
    write(f.path,std::string(1024*1024+1,'x'));CTEST_THROWS(Error,f.history.rewind(first,false,f.context));CTEST_COMPARE(iiFileProvider::fsio::PathInfo(f.path).bytes(),1024*1024+1);
 }
 void partialIoFailureReportsRestoredFilesPrecisely(){
    Fixture f;const auto nested=f.work+"/z";CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(nested));const auto path=nested+"/file";write(path,"second original");
    const auto first=f.checkpoint();f.edit(f.path,"new");f.edit(path,"second new");const auto mode=iiFileProvider::fsio::PathInfo(nested).permissions();
    #ifdef _WIN32
    HANDLE blocked=CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    CTEST_CHECK(blocked!=INVALID_HANDLE_VALUE);
#else
    CTEST_CHECK(iiFileProvider::fsio::setMode(nested,std::filesystem::perms::owner_read|std::filesystem::perms::owner_exec));
#endif
    const auto result=f.history.rewind(first,false,f.context);const auto readable=read(path);
    #ifdef _WIN32
    CloseHandle(blocked);
#else
    const bool permissionsRestored=iiFileProvider::fsio::setMode(nested,mode);CTEST_CHECK(permissionsRestored);
#endif
    CTEST_CHECK(!result["complete"].flag());CTEST_COMPARE(result["filesRestored"].array(),ii::json::Array{f.path});CTEST_COMPARE(result["errors"].array().size(),1);
    CTEST_COMPARE(read(f.path),"original\r\n");CTEST_COMPARE(readable,"second new");
 }
 void engineCreatesMessageCheckpointsAndExpiresReadsAfterRewind(){
    Fixture f;auto registry=tools(f.work);auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);auto model=std::make_shared<EditModel>();
    a::Engine engine(model,registry,policy,options(f.root.join("sessions")));const auto id=engine.createSession("fixture",f.work).id;
    a::RunRequest request;request.sessionId=id;request.prompt="change";const auto run=engine.run(request).result.get();CTEST_CHECK_MESSAGE(run.status==a::RunStatus::Completed,(run.errorMessage).c_str());CTEST_COMPARE(read(f.path),"edited");
    const auto messages=engine.session(id).messages;const auto first=messages.front().id;CTEST_COMPARE(engine.fileCheckpoints(id)["snapshots"].array().front().object()["message_id"].text(),first);
    const auto dry=engine.rewindFiles(id,first,true);CTEST_CHECK_MESSAGE(!dry.isError,(dry.text).c_str());CTEST_COMPARE(read(f.path),"edited");
    const auto result=engine.rewindFiles(id,first);CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(read(f.path),"original\r\n");CTEST_COMPARE(engine.session(id).messages.size(),messages.size());
    a::ToolContext context{id,{},f.work};auto guard=engine.bindWorkspaceContext(context,true);
    CTEST_CHECK(a::ToolRunner(registry,policy).run({uuid(),"Write",{{"path","file.txt"},{"content","stale read"}}},context).isError);
    a::ToolContext independent{id,{},f.work};CTEST_CHECK(!engine.bindWorkspaceContext(independent,false));
    CTEST_THROWS(Error,engine.checkpointFiles(id));guard.reset();const auto fork=engine.forkSession(id);
    CTEST_COMPARE(engine.fileCheckpoints(fork.id)["snapshots"],engine.fileCheckpoints(id)["snapshots"]);
 }
 void nativeControlsTrackNewFilesAndRespectCurrentWriteDeny(){
    Fixture f;auto registry=tools(f.work);auto allow=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);auto model=std::make_shared<EditModel>();const auto config=options(f.root.join("sessions"));std::string id,point;
    {a::Engine engine(model,registry,allow,config);id=engine.createSession("fixture",f.work).id;point=engine.checkpointFiles(id)["message_id"].text();
        a::ToolContext context{id,{},f.work};auto guard=engine.bindWorkspaceContext(context,true);
        CTEST_CHECK(!a::ToolRunner(registry,allow).run({uuid(),"Write",{{"path","created"},{"content","new"}}},context).isError);}
    auto deny=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass,std::vector<a::PermissionRule>{{"Write(*)",a::PermissionBehavior::Deny}});
    a::Engine denied(model,registry,deny,config);CTEST_CHECK(denied.rewindFiles(id,point).isError);CTEST_COMPARE(read(f.work+"/created"),"new");
    a::Engine resumed(model,registry,allow,config);CTEST_CHECK(!resumed.rewindFiles(id,point).isError);CTEST_CHECK(!agent_ctest::exists(f.work+"/created"));
 }
 void approvalCannotRestoreIntoARevokedAdditionalDirectory(){
    class Policy:public a::PermissionPolicy {public:std::string extra;bool granted=true;
        a::PermissionDecision decide(const a::ToolDefinition& tool,const ii::json::Object&,const a::ToolContext&)const override{return {tool.name=="RewindFiles"?a::PermissionBehavior::Ask:a::PermissionBehavior::Allow,{}};}
        std::vector<std::string> workingDirectories(const a::ToolContext& c)const override{return granted?std::vector<std::string>{c.workingDirectory,extra}:std::vector<std::string>{c.workingDirectory};}
    };
    Fixture f;auto registry=tools(f.work);auto policy=std::make_shared<Policy>();policy->extra=f.root.join("extra");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(policy->extra));
    auto config=options(f.root.join("sessions"));config.permission=[policy](const auto&,const auto&,const auto&){policy->granted=false;return true;};
    a::Engine engine(std::make_shared<EditModel>(),registry,policy,config);const auto id=engine.createSession("fixture",f.work).id;const auto point=engine.checkpointFiles(id)["message_id"].text();
    const auto path=policy->extra+"/file";{a::ToolContext context{id,{},f.work};auto guard=engine.bindWorkspaceContext(context,true);
        CTEST_CHECK(!a::ToolRunner(registry,policy).run({uuid(),"Write",{{"path",path},{"content","preserve"}}},context).isError);}
    const auto result=engine.rewindFiles(id,point);CTEST_CHECK(result.isError);CTEST_COMPARE(read(path),"preserve");
 }
 void projectMemoryDoesNotJoinWorkspaceHistory(){
    Fixture f;auto registry=tools(f.work);auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);auto config=options(f.root.join("sessions"));
    config.projectMemoryEnabled=true;config.memoryRecall.enabled=false;config.memoryExtraction.enabled=false;
    a::Engine engine(std::make_shared<EditModel>(),registry,policy,config);const auto id=engine.createSession("fixture",f.work).id;
    const auto point=engine.checkpointFiles(id)["message_id"].text();const auto index=engine.memory(id)["index_path"].text();
    const auto result=engine.runMemoryTool(id,"Write",{{"path",index},{"content","persistent note"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
    CTEST_COMPARE(engine.fileCheckpoints(id)["total_tracked_files"].int32(),0);CTEST_CHECK(!engine.rewindFiles(id,point).isError);CTEST_COMPARE(read(index),"persistent note");
 }
 void apiAndMcpBindHistoryToAuthenticatedOwner(){
    Fixture f;auto registry=tools(f.work);auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);auto model=std::make_shared<EditModel>();
    a::ApiOptions config{.engine={.decision={.enabled=false}}};config.engine=options({});config.workingDirectory=f.work;config.stateDirectory=f.root.join("api");config.clientTokens={{"society",std::string(48,'a')},{"dreamscapes",std::string(48,'b')}};
    a::Api api(model,registry,policy,config);auto call=[&](std::string method,ii::json::Object params={},std::string token=std::string(48,'a')){return api.dispatch(method,params,token).result.get().object();};
    CTEST_CHECK(call("agent.info")["file_checkpoints_enabled"].flag());const auto id=call("agent.sessions.create",{{"model","fixture"}})["session_id"].text();
    const auto run=call("agent.run",{{"session_id",id},{"prompt","change"}});CTEST_COMPARE(read(f.path),"edited");
    const auto history=call("agent.checkpoints.list",{{"session_id",id}});CTEST_CHECK_MESSAGE(!history["snapshots"].array().empty(),ii::json::serialize(ii::json::Object{{"history",history},{"run",run}}).data());
    const auto point=history["snapshots"].array().front().object()["message_id"].text();
    const auto child=call("agent.sessions.fork",{{"session_id",id}})["session_id"].text();CTEST_CHECK(child!=id&&!child.empty());
    CTEST_THROWS(Error,call("agent.sessions.fork",{{"session_id",child}},std::string(48,'b')));
    CTEST_CHECK(!call("agent.checkpoints.rewind",{{"session_id",child},{"message_id",point}})["is_error"].flag());CTEST_COMPARE(read(f.path),"original\r\n");
    CTEST_THROWS(Error,call("agent.checkpoints.list",{{"session_id",id}},std::string(48,'b')));
    CTEST_THROWS(Error,call("agent.checkpoints.rewind",{{"session_id",id},{"message_id",point},{"dry_run","false"}}));
    auto engine=std::make_shared<a::Engine>(model,registry,policy,options(f.root.join("mcp")));a::McpServerOptions mo;mo.engine=engine;mo.model="fixture";mo.workingDirectory=f.work;
    const auto serverOptions=a::mcpServerOptions(registry,policy,mo);CTEST_CHECK(serverOptions.experimentalCapabilities.contains("iisacc/fileCheckpoints"));CTEST_CHECK(serverOptions.experimentalCapabilities.contains("iisacc/sessionFork"));mcp::ServerSession server(serverOptions);
    int number=0;auto rpc=[&](std::string method,ii::json::Object params){const int n=++number;server.receive(ii::json::Object{{"jsonrpc","2.0"},{"id",n},{"method",method},{"params",params}});
        for(int i=0;i<400;++i)for(const auto& v:server.takeMessages(10))if(v.object()["id"]==n)return v.object();throw std::runtime_error("MCP timeout");};
    rpc("initialize",{{"protocolVersion","2025-11-25"},{"capabilities",ii::json::Object{}},{"clientInfo",ii::json::Object{{"name","test"},{"version","1"}}}});server.receive(ii::json::Object{{"jsonrpc","2.0"},{"method","notifications/initialized"}});
    auto tool=[&](std::string name,ii::json::Object args={}){const auto response=rpc("tools/call",{{"name",name},{"arguments",args}});if(response.contains("error"))throw std::runtime_error(ii::json::serialize(response).data());return response["result"].object();};
    const auto checkpoint=tool("iiLocalLLM.agent.checkpoints.create")["structuredContent"].object()["message_id"].text();
    CTEST_CHECK(!tool("Write",{{"path","mcp.txt"},{"content","new"}})["isError"].flag());CTEST_COMPARE(read(f.work+"/mcp.txt"),"new");
    const auto old=tool("iiLocalLLM.agent.session")["structuredContent"].object()["session_id"].text();
    CTEST_CHECK(!tool("Read",{{"path","file.txt"}})["isError"].flag());
    const auto edited=tool("Write",{{"path","file.txt"},{"content","mcp edit"}});CTEST_CHECK(!edited["isError"].flag());
    const auto backup=edited["structuredContent"].object()["backup_path"].text();CTEST_CHECK_MESSAGE(backup.contains('/'+old+"/artifacts/"),(backup).c_str());
    CTEST_CHECK(tool("iiLocalLLM.agent.fork",{{"session_id",id}})["isError"].flag());
    const auto forked=tool("iiLocalLLM.agent.fork");CTEST_CHECK_MESSAGE(!forked["isError"].flag(),ii::json::serialize(forked).data());
    const auto newId=forked["structuredContent"].object()["session_id"].text();CTEST_CHECK(!newId.empty()&&newId!=old);
    CTEST_COMPARE(tool("iiLocalLLM.agent.session")["structuredContent"].object()["session_id"].text(),newId);
    auto copied=backup;agent_text::substitute(copied,'/'+old+"/artifacts/",'/'+newId+"/artifacts/");CTEST_COMPARE(read(copied),"original\r\n");
    const auto restored=tool("iiLocalLLM.agent.checkpoints.rewind",{{"message_id",checkpoint}});CTEST_CHECK_MESSAGE(!restored["isError"].flag(),ii::json::serialize(restored).data());CTEST_CHECK(!agent_ctest::exists(f.work+"/mcp.txt"));
    CTEST_COMPARE(read(f.path),"original\r\n");
 }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    FileCheckpointTests tests;
    runner.run("restoresFirstVersionWithinATurnAndLaterVersionsAcrossTurns", [&] { tests.restoresFirstVersionWithinATurnAndLaterVersionsAcrossTurns(); });
    runner.run("lateTrackedFilesUseFirstBackupAndEmptyNewFilesAreDeleted", [&] { tests.lateTrackedFilesUseFirstBackupAndEmptyNewFilesAreDeleted(); });
    runner.run("deletedTrackedFilesAndPermissionsAreRestored", [&] { tests.deletedTrackedFilesAndPermissionsAreRestored(); });
    runner.run("preflightCorruptionAndChangedPreviewNeverOverwriteOtherFiles", [&] { tests.preflightCorruptionAndChangedPreviewNeverOverwriteOtherFiles(); });
    runner.run("rejectsSymlinksPrivateRootsForeignScopesAndTamperedManifest", [&] { tests.rejectsSymlinksPrivateRootsForeignScopesAndTamperedManifest(); });
    runner.run("retentionKeepsFirstBackupsAndBoundsSnapshotCount", [&] { tests.retentionKeepsFirstBackupsAndBoundsSnapshotCount(); });
    runner.run("cancellationAndOversizeFailBeforeMutation", [&] { tests.cancellationAndOversizeFailBeforeMutation(); });
    runner.run("partialIoFailureReportsRestoredFilesPrecisely", [&] { tests.partialIoFailureReportsRestoredFilesPrecisely(); });
    runner.run("engineCreatesMessageCheckpointsAndExpiresReadsAfterRewind", [&] { tests.engineCreatesMessageCheckpointsAndExpiresReadsAfterRewind(); });
    runner.run("nativeControlsTrackNewFilesAndRespectCurrentWriteDeny", [&] { tests.nativeControlsTrackNewFilesAndRespectCurrentWriteDeny(); });
    runner.run("approvalCannotRestoreIntoARevokedAdditionalDirectory", [&] { tests.approvalCannotRestoreIntoARevokedAdditionalDirectory(); });
    runner.run("projectMemoryDoesNotJoinWorkspaceHistory", [&] { tests.projectMemoryDoesNotJoinWorkspaceHistory(); });
    runner.run("apiAndMcpBindHistoryToAuthenticatedOwner", [&] { tests.apiAndMcpBindHistoryToAuthenticatedOwner(); });
    return runner.result();
}
