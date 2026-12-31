#include "NativeFixture.h"
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <filesystem>
#include <memory>
#include <AgentFiles.h>
#include <RequestId.h>
#include "native_link.h"
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/SessionStore.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include "EventWait.h"
#include <iiFileProviderPresentation.h>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void write(const std::string& path,const std::string& bytes){if(!iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent()))throw std::runtime_error("mkdir");iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(f,fPathForIO)||agent_files::write(f,bytes)!=bytes.size())throw std::runtime_error("write");}
std::string read(const std::string& path){iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openRead(f,fPathForIO))throw std::runtime_error("read");return agent_files::read(f,f.size());}
struct Fixture {
    agent_ctest::Workspace root;
    std::string work=root.join("work"),state=root.join("sessions");
    a::SessionStore store{state};
    Fixture(){if(!iiFileProvider::fsio::ensureDirectory(work))throw std::runtime_error("work");}
    ~Fixture(){try{iiFileProvider::native::Presentation::cancelPending(iiFileProvider::fsio::path(root.path()));}catch(...){}}
    std::string artifacts(const std::string& id)const{return state+'/'+id+"/artifacts";}
};
class EditModel:public a::Model {public:
    a::ModelReply generate(const a::ModelRequest& r,const CancellationToken&,const TextCallback&)override{
        if(r.messages.back().role==a::MessageRole::User)return {{},{{"read-"+std::to_string(r.messages.size()),"Read",{{"path","file"}}}}};
        for(auto it=r.messages.crbegin();it!=r.messages.crend();++it)if(!it->toolCalls.empty()){
            if(it->toolCalls.back().name=="Read")return {{},{{"write-"+std::to_string(r.messages.size()),"Write",{{"path","file"},{"content","edited"}}}}};break;}
        return {"done",{}};
    }
};
a::EngineOptions options(const Fixture& f){a::EngineOptions o{.decision={.enabled=false}};o.sessionsDirectory=f.state;o.fileCheckpointsEnabled=true;o.skills.enabled=false;o.toolSearch.enabled=false;o.projectContext.enabled=false;o.compaction.automatic=false;return o;}
std::shared_ptr<a::ToolRegistry> registry(const Fixture& f){auto r=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*r,f.work);return r;}
}
class SessionForkTests final {
public:
 void fullForkClonesBytesPermissionsAndNestedReferences(){
    Fixture f;const auto parent=f.store.create("fixture",{},f.work);const auto from=f.artifacts(parent.id);
    const auto bytes=std::string("raw\0bytes\r\n",11);write(from+"/nested/result",bytes);write(from+"/.unreferenced","direct control output");
    CTEST_CHECK(iiFileProvider::fsio::setMode(from+"/nested/result",std::filesystem::perms::owner_read|std::filesystem::perms::owner_write));
    {auto lease=f.store.acquire(parent.id);a::Message user{"u",a::MessageRole::User,"Inspect "+from+"/nested/result"};
        user.data={{"path",from+"/nested/result"}};user.content={ii::json::Object{{"type","text"},{"text",from+"/nested/result"}}};
        user.metadata={{"nested",ii::json::Array{from+"/nested/result"}}};lease->append(user);}
    const auto fork=f.store.fork(parent.id);const auto to=f.artifacts(fork.id);CTEST_COMPARE(fork.parentSessionId,parent.id);
    CTEST_COMPARE(read(to+"/nested/result"),bytes);CTEST_COMPARE(read(to+"/.unreferenced"),"direct control output");
    CTEST_COMPARE(iiFileProvider::fsio::PathInfo(to+"/nested/result").permissions(),iiFileProvider::fsio::PathInfo(from+"/nested/result").permissions());
    const auto message=a::toJson(fork.messages.front());const auto json=ii::json::serialize(message);CTEST_CHECK(!json.contains(from));CTEST_CHECK(json.contains(to));
    write(to+"/nested/result","child");CTEST_COMPARE(read(from+"/nested/result"),bytes);
    write(from+"/nested/result","parent");CTEST_COMPARE(read(to+"/nested/result"),"child");
    CTEST_COMPARE(f.store.load(fork.id).messages,fork.messages);CTEST_CHECK(f.store.load(parent.id).messages.front().text.contains(from));
 }
 void boundedForkDoesNotCopyFutureOrUnreferencedArtifacts(){
    Fixture f;const auto parent=f.store.create("fixture",{},f.work);const auto from=f.artifacts(parent.id);
    write(from+"/early","early");write(from+"/ear","short prefix");write(from+"/later","later");write(from+"/orphan","orphan");
    {auto lease=f.store.acquire(parent.id);lease->append({"early",a::MessageRole::User,from+"/early"});lease->append({"later",a::MessageRole::User,from+"/later"});}
    const auto fork=f.store.fork(parent.id,"early");CTEST_COMPARE(fork.messages.size(),1);CTEST_COMPARE(read(f.artifacts(fork.id)+"/early"),"early");
    CTEST_CHECK(!agent_ctest::exists(f.artifacts(fork.id)+"/later"));CTEST_CHECK(!agent_ctest::exists(f.artifacts(fork.id)+"/orphan"));
    CTEST_CHECK(!agent_ctest::exists(f.artifacts(fork.id)+"/ear"));
 }
 void unsafeArtifactsLeaveNoPublishedOrPartialFork(){
    Fixture f;const auto parent=f.store.create("fixture",{},f.work);const auto from=f.artifacts(parent.id);
    write(from+"/a","safe");write(f.root.join("outside"),"private");CTEST_CHECK(createNativeTestLink(f.root.join("outside"),from+"/z"));
    CTEST_THROWS(Error,f.store.fork(parent.id));CTEST_COMPARE(f.store.list(),std::vector<std::string>{parent.id});
    CTEST_COMPARE(iiFileProvider::fsio::PathInfo(f.state).names({.kind=iiFileProvider::fsio::Listing::Kind::directories}),std::vector<std::string>{parent.id});CTEST_COMPARE(read(f.root.join("outside")),"private");
 }
 void unreadableArtifactDirectoryCannotSilentlyLoseFiles(){
    Fixture f;const auto parent=f.store.create("fixture",{},f.work);const auto from=f.artifacts(parent.id);write(from+"/nested/result","evidence");
#ifdef _WIN32
    const auto artifact=from+"/nested/result";
    HANDLE blocked=CreateFileW(reinterpret_cast<LPCWSTR>(artifact.utf16()),GENERIC_READ,0,nullptr,OPEN_EXISTING,0,nullptr);
    CTEST_CHECK(blocked!=INVALID_HANDLE_VALUE);
    bool failed=false;try{(void)f.store.fork(parent.id);}catch(const Error&){failed=true;}
    CloseHandle(blocked);CTEST_CHECK(failed);CTEST_COMPARE(f.store.list(),std::vector<std::string>{parent.id});
#else
    for(const auto& directory:std::vector<std::string>{from,from+"/nested"}){
        const auto permissions=iiFileProvider::fsio::PathInfo(directory).permissions();CTEST_CHECK(iiFileProvider::fsio::setMode(directory,{}));bool failed=false;
        try{(void)f.store.fork(parent.id);}catch(const Error&){failed=true;}
        const bool restored=iiFileProvider::fsio::setMode(directory,permissions);CTEST_CHECK(restored);CTEST_CHECK(failed);CTEST_COMPARE(f.store.list(),std::vector<std::string>{parent.id});
    }
#endif
 }
 void compactionAndToolReferencesUseCopiedArtifacts(){
    Fixture f;const auto parent=f.store.create("fixture",{},f.work);const auto from=f.artifacts(parent.id);write(from+"/result","evidence");
    {auto lease=f.store.acquire(parent.id);lease->append({"u",a::MessageRole::User,"inspect"});
        lease->append({"a",a::MessageRole::Assistant,{},{{"call","Read",{{"path",from+"/result"}}}}});
        lease->append({"t",a::MessageRole::Tool,"Full output: "+from+"/result",{},"call"});lease->append({"next",a::MessageRole::User,"continue"});
        a::Compaction c;c.id=iiLocalLLM::detail::requestId();c.atMessageId="next";c.throughMessageId="t";
        c.summary="Evidence in "+from+"/result";c.inputTokensBefore=200;c.inputTokensAfter=100;lease->compact(c);}
    const auto child=f.store.fork(parent.id);const auto to=f.artifacts(child.id);CTEST_COMPARE(child.compactions.size(),1);
    CTEST_COMPARE(child.messages[1].toolCalls.front().arguments["path"].text(),to+"/result");CTEST_COMPARE(child.compactions.front().summary,"Evidence in "+to+"/result");
    CTEST_CHECK(a::pendingToolCalls(child.messages).empty());CTEST_COMPARE(f.store.load(child.id).compactions.front().summary,child.compactions.front().summary);
    const auto early=f.store.fork(parent.id,"t");CTEST_CHECK(early.compactions.empty());CTEST_COMPARE(read(f.artifacts(early.id)+"/result"),"evidence");
 }
 void engineForkRetainsCheckpointAndParentRemovalDoesNotBreakChild(){
    Fixture f;write(f.work+"/file","original\r\n");auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    a::Engine engine(std::make_shared<EditModel>(),registry(f),policy,options(f));const auto parent=engine.createSession("fixture",f.work).id;
    const auto run=engine.run({parent,"edit"}).result.get();CTEST_CHECK_MESSAGE(run.status==a::RunStatus::Completed,(run.errorMessage).c_str());
    const auto message=engine.session(parent).messages.front().id;const auto manual=engine.checkpointFiles(parent)["message_id"].text();
    const auto child=engine.forkSession(parent);CTEST_COMPARE(engine.fileCheckpoints(child.id)["snapshots"].array().size(),2);
    auto disabled=options(f);disabled.fileCheckpointsEnabled=false;a::Engine paused(std::make_shared<EditModel>(),registry(f),policy,disabled);
    const auto preserved=paused.forkSession(parent);CTEST_COMPARE(engine.fileCheckpoints(preserved.id)["snapshots"].array().size(),2);
    const auto prefix=engine.forkSession(parent,message);CTEST_COMPARE(prefix.messages.size(),1);CTEST_COMPARE(engine.fileCheckpoints(prefix.id)["snapshots"].array().size(),1);
    for(const auto& path:std::vector<std::string>{f.state+"/file-checkpoints/"+parent,f.artifacts(parent)}) {
        // Simulate removal after the provider has stopped publishing derived
        // information into these parent-owned directories.
        iiFileProvider::native::Presentation::cancelPending(iiFileProvider::fsio::path(path));
        CTEST_CHECK(agent_files::removeOwned(path));
    }
    CTEST_CHECK(!engine.rewindFiles(child.id,message).isError);CTEST_COMPARE(read(f.work+"/file"),"original\r\n");
    CTEST_CHECK(!engine.rewindFiles(child.id,manual).isError);CTEST_COMPARE(read(f.work+"/file"),"edited");
    a::Engine reopened(std::make_shared<EditModel>(),registry(f),policy,options(f));CTEST_CHECK(!reopened.rewindFiles(child.id,message).isError);CTEST_COMPARE(read(f.work+"/file"),"original\r\n");
 }
 void oversizedArtifactsAndPrepublicationFailureAreAtomic(){
    Fixture f;const auto parent=f.store.create("fixture",{},f.work);const auto from=f.artifacts(parent.id);write(from+"/large",{});
    {iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(from+"/large");CTEST_CHECK(agent_files::openWrite(file,filePathForIO));CTEST_CHECK(file.resize(64*1024*1024+1));}
    CTEST_THROWS(Error,f.store.fork(parent.id));CTEST_COMPARE(f.store.list(),std::vector<std::string>{parent.id});
    write(from+"/large","small");std::string proposed;
    CTEST_THROWS(Error,f.store.fork(parent.id,{},[&](const a::Session& child){proposed=child.id;
        if(f.store.list()!=std::vector<std::string>{parent.id})throw std::runtime_error("published too early");
        if(read(f.artifacts(child.id)+"/large")!="small")throw std::runtime_error("copy not prepared");
        throw Error(ErrorCode::StorageFailure,"injected external-state failure");}));
    CTEST_CHECK(!proposed.empty());CTEST_CHECK(!agent_ctest::exists(f.state+'/'+proposed));CTEST_COMPARE(f.store.list(),std::vector<std::string>{parent.id});
 }
 void boundedCheckpointsExcludeFutureOnlyFilesAndCorruptionRollsBack(){
    Fixture f;const auto parent=f.store.create("fixture",{},f.work);const auto first=iiLocalLLM::detail::requestId(),later=iiLocalLLM::detail::requestId();
    {auto lease=f.store.acquire(parent.id);lease->append({first,a::MessageRole::User,"first"});lease->append({later,a::MessageRole::User,"later"});}
    a::FileCheckpoints history(f.state+"/file-checkpoints");a::ToolContext c{parent.id,{},f.work};c.fileCheckpointId=first;
    write(f.work+"/early","before");history.checkpoint(first,c);history.track(f.work+"/early","before",c);write(f.work+"/early","after");
    c.fileCheckpointId=later;history.checkpoint(later,c);history.track(f.work+"/late",{},c);write(f.work+"/late","future");
    auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);a::Engine engine(std::make_shared<EditModel>(),registry(f),policy,options(f));
    const auto child=engine.forkSession(parent.id,first);CTEST_CHECK(!engine.rewindFiles(child.id,first).isError);CTEST_COMPARE(read(f.work+"/early"),"before");CTEST_COMPARE(read(f.work+"/late"),"future");
    const auto digest=std::string(iiFileProvider::native::sha256("before"));
    write(f.state+"/file-checkpoints/"+parent.id+'/'+digest+".blob","corrupt");const auto before=f.store.list();
    CTEST_THROWS(Error,engine.forkSession(parent.id));CTEST_COMPARE(f.store.list(),before);
    CTEST_COMPARE(iiFileProvider::fsio::PathInfo(f.state+"/file-checkpoints").names({.kind=iiFileProvider::fsio::Listing::Kind::directories}).size(),2);
    CTEST_CHECK(!engine.rewindFiles(child.id,first).isError);
 }
 void failedPermissionInheritanceDoesNotPublishOrLeakBackups(){
    struct Policy:public a::PermissionPolicy{
        mutable std::string child,forgotten;
        a::PermissionDecision decide(const a::ToolDefinition&,const ii::json::Object&,const a::ToolContext&)const override{return {a::PermissionBehavior::Allow,{}};}
        void inheritSession(const a::ToolContext&,const a::ToolContext& c)const override{child=c.sessionId;throw Error(ErrorCode::ResourceLimit,"injected permission limit");}
        void forgetSession(const a::ToolContext& c)const override{forgotten=c.sessionId;}
    };
    Fixture f;auto policy=std::make_shared<Policy>();a::Engine engine(std::make_shared<EditModel>(),registry(f),policy,options(f));const auto parent=engine.createSession("fixture",f.work).id;
    engine.checkpointFiles(parent);write(f.artifacts(parent)+"/file","backup");CTEST_THROWS(Error,engine.forkSession(parent));
    CTEST_CHECK(!policy->child.empty());CTEST_COMPARE(policy->forgotten,policy->child);CTEST_COMPARE(engine.sessions(),std::vector<std::string>{parent});
    CTEST_CHECK(iiFileProvider::native::Presentation::waitForIdle(std::chrono::seconds(5)));
    CTEST_CHECK(!agent_ctest::exists(f.state+'/'+policy->child));CTEST_CHECK(!agent_ctest::exists(f.state+"/file-checkpoints/"+policy->child));CTEST_COMPARE(read(f.artifacts(parent)+"/file"),"backup");
 }
 void checkpointLockAndCancellationLeaveDestinationAbsent(){
    Fixture f;auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);a::Engine engine(std::make_shared<EditModel>(),registry(f),policy,options(f));
    const auto parent=engine.createSession("fixture",f.work).id;engine.checkpointFiles(parent);write(f.artifacts(parent)+"/data","owned");
    iiFileProvider::native::FileLease lock(f.state+"/file-checkpoints/"+parent+"/history.lock");CTEST_CHECK(lock.acquire());
    CTEST_THROWS(Error,engine.forkSession(parent));CTEST_COMPARE(engine.sessions(),std::vector<std::string>{parent});lock.release();
    const auto child=iiLocalLLM::detail::requestId();a::ToolContext c{parent,{},f.work};c.cancellation.cancel();
    a::FileCheckpoints history(f.state+"/file-checkpoints");CTEST_THROWS(Error,history.fork(c,child));CTEST_CHECK(!agent_ctest::exists(f.state+"/file-checkpoints/"+child));
 }
 void mcpForkRejectsBusyOwnerAndHonorsHostDenial(){
    struct Waiting:public a::Model {std::atomic<bool> waiting=false,release=false;
        a::ModelReply generate(const a::ModelRequest&,const CancellationToken& token,const TextCallback&)override{
            waiting=true;while(!release){token.throwIfCancelled();std::this_thread::sleep_for(std::chrono::milliseconds(5));}return {"done",{}};
        }};
    Fixture f;auto model=std::make_shared<Waiting>();auto tools=registry(f);auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    auto engine=std::make_shared<a::Engine>(model,tools,policy,options(f));a::McpServerOptions config;config.engine=engine;config.model="fixture";config.workingDirectory=f.work;
    const auto server=a::mcpServerOptions(tools,policy,config);mcp::ServerRequestContext c;c.sessionId="connection";
    const auto call=[&](std::string name,ii::json::Object args=ii::json::Object{}){return server.handlers.at("tools/call")({{"name",name},{"arguments",args}},c);};
    auto running=std::async(std::launch::async,[&]{return call("iiLocalLLM.agent.run",{{"prompt","wait"}});});
    struct Release{std::shared_ptr<Waiting> model;~Release(){model->release=true;}} release{model};
    CTEST_WAIT_VERIFY(model->waiting.load(),5000);
    auto attempted=std::async(std::launch::async,[&]{return call("iiLocalLLM.agent.fork");});
    const bool ready=attempted.wait_for(std::chrono::seconds(5))==std::future_status::ready;model->release=true;
    const auto rejected=attempted.get();CTEST_CHECK(!running.get()["isError"].flag());CTEST_CHECK(ready);CTEST_CHECK(rejected["isError"].flag());CTEST_COMPARE(engine->sessions().size(),1);
    const auto child=call("iiLocalLLM.agent.fork");CTEST_CHECK_MESSAGE(!child["isError"].flag(),ii::json::serialize(child).data());CTEST_COMPARE(engine->sessions().size(),2);
    auto denied=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass,std::vector<a::PermissionRule>{{"iiLocalLLM.agent.fork",a::PermissionBehavior::Deny}});
    const auto locked=a::mcpServerOptions(tools,denied,config);const auto deniedResult=locked.handlers.at("tools/call")({{"name","iiLocalLLM.agent.fork"},{"arguments",ii::json::Object{}}},c);
    CTEST_CHECK(deniedResult["isError"].flag());CTEST_COMPARE(engine->sessions().size(),2);
    server.onClosed(c.sessionId);
 }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    SessionForkTests tests;
    runner.run("fullForkClonesBytesPermissionsAndNestedReferences", [&] { tests.fullForkClonesBytesPermissionsAndNestedReferences(); });
    runner.run("boundedForkDoesNotCopyFutureOrUnreferencedArtifacts", [&] { tests.boundedForkDoesNotCopyFutureOrUnreferencedArtifacts(); });
    runner.run("unsafeArtifactsLeaveNoPublishedOrPartialFork", [&] { tests.unsafeArtifactsLeaveNoPublishedOrPartialFork(); });
    runner.run("unreadableArtifactDirectoryCannotSilentlyLoseFiles", [&] { tests.unreadableArtifactDirectoryCannotSilentlyLoseFiles(); });
    runner.run("compactionAndToolReferencesUseCopiedArtifacts", [&] { tests.compactionAndToolReferencesUseCopiedArtifacts(); });
    runner.run("engineForkRetainsCheckpointAndParentRemovalDoesNotBreakChild", [&] { tests.engineForkRetainsCheckpointAndParentRemovalDoesNotBreakChild(); });
    runner.run("oversizedArtifactsAndPrepublicationFailureAreAtomic", [&] { tests.oversizedArtifactsAndPrepublicationFailureAreAtomic(); });
    runner.run("boundedCheckpointsExcludeFutureOnlyFilesAndCorruptionRollsBack", [&] { tests.boundedCheckpointsExcludeFutureOnlyFilesAndCorruptionRollsBack(); });
    runner.run("failedPermissionInheritanceDoesNotPublishOrLeakBackups", [&] { tests.failedPermissionInheritanceDoesNotPublishOrLeakBackups(); });
    runner.run("checkpointLockAndCancellationLeaveDestinationAbsent", [&] { tests.checkpointLockAndCancellationLeaveDestinationAbsent(); });
    runner.run("mcpForkRejectsBusyOwnerAndHonorsHostDenial", [&] { tests.mcpForkRejectsBusyOwnerAndHonorsHostDenial(); });
    return runner.result();
}
