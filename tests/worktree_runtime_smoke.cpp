#include "ChildFixture.h"
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool ok,const char* message){if(!ok)throw std::runtime_error(message);}
void write(const std::string& path,const std::string& bytes){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openWrite(file,filePathForIO)&&agent_files::write(file,bytes)==bytes.size(),"Cannot write fixture");}
std::string read(const std::string& path){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openRead(file,filePathForIO),"Cannot read fixture");return agent_files::read(file,file.size());}
void git(const std::string& root,const std::vector<std::string>& args){require(agent_ctest::run("git",args,root).code==0,"Fixture Git failed");}
}
int main(int argc,char** argv){if(argc!=3)return 2;
    try {
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create fixture");
        const auto work=root.join("work");iiFileProvider::fsio::ensureDirectory(work);git(work,{"init","-q","-b","main"});git(work,{"config","user.name","Fixture"});git(work,{"config","user.email","fixture@example.invalid"});
        const auto marker="owned_"+agent_ctest::uniqueSuffix().substr(0,12);
        write(work+"/marker.txt",marker);git(work,{"add","."});git(work,{"commit","-qm","initial"});
        const auto uri=std::string(argv[2]),catalog=iiFileProvider::fsio::PathInfo(std::string(argv[1])).join(modelId(uri));
        const auto manifest=parseModelManifest(ii::json::read_document(read(catalog+"/manifest.json")).value_or(ii::json::Item{}).object());
        const auto models=root.join("models"),package=models+'/'+manifest.id;iiFileProvider::fsio::ensureDirectory(package);
        for(const auto& item:manifest.files){const auto target=package+'/'+item.path;iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(target).parent());std::error_code error;
            std::filesystem::create_hard_link((catalog+'/'+item.path),target,error);require(!error||agent_ctest::copy(catalog+'/'+item.path,target),"Cannot provision model");}
        write(package+"/manifest.json",ii::json::serialize(manifestObject(manifest)));
        ServiceOptions so;so.modelsDirectory=models;Service service(so);ModelLoadRequest load{uri,8192};load.options={{"tool_grammar",true},{"enable_thinking",false}};service.loadModel(load).get();
        auto model=std::make_shared<a::ServiceModel>(service);auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::DontAsk,std::vector<a::PermissionRule>{{"EnterWorktree",a::PermissionBehavior::Allow},{"ExitWorktree",a::PermissionBehavior::Allow}});
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("sessions");eo.worktrees.enabled=true;eo.worktrees.deferred=false;eo.worktrees.fetchMissingBase=false;eo.worktrees.directory=root.join("worktrees");
        eo.projectContext.enabled=false;eo.skills.enabled=false;eo.compaction.automatic=false;eo.toolSearch.enabled=false;
        eo.toolFilter=[](const a::ToolDefinition& tool){return std::set<std::string>{"EnterWorktree","ExitWorktree","Read"}.contains(tool.name);};
        ii::json::Array calls;eo.hooks.push_back([&](const a::HookInput& input,const auto&){if(input.kind==a::HookKind::AfterTool)
            calls.push_back(ii::json::Object{{"name",input.call.name},{"arguments",input.call.arguments},{"result",input.result.data},{"is_error",input.result.isError}});return a::HookResult{};});
        a::Engine engine(model,registry,policy,eo);const auto session=engine.createSession(uri,work,"Follow the user's requested worktree sequence with real tool calls. Read the marker only after entering the worktree. Do not guess the marker.");
        a::RunRequest request{session.id,"Create and enter a worktree named native using EnterWorktree. Then read marker.txt using Read. Then leave it using ExitWorktree with action keep. Finally return only the exact marker you read."};
        request.maxTurns=8;request.generation.maxTokens=1024;request.generation.temperature=0;
        const auto result=engine.run(request).result.get();std::cerr<<ii::json::serialize(a::toJson(result)).data()<<std::endl;
        require(result.status==a::RunStatus::Completed&&result.text.contains(marker),"Native model did not finish the worktree request with the observed marker");
        require(calls.size()==3,"Expected EnterWorktree, Read, ExitWorktree exactly once");
        const auto path=calls.front().object()["result"].object()["worktreePath"].text();
        for(const auto& call:calls)require(!call.object()["is_error"].flag(),"Native model tool failed");
        require(calls[0].object()["name"]=="EnterWorktree"&&calls[1].object()["name"]=="Read"&&calls[2].object()["name"]=="ExitWorktree","Native tool order was incorrect");
        require(calls[1].object()["result"].object()["path"]==path+"/marker.txt","Native Read used the wrong workspace");
        require(engine.session(session.id).workingDirectory==work&&!engine.worktreeStatus(session.id)["active"].flag(),"Native model did not return to the original workspace");
        require(iiFileProvider::fsio::PathInfo(path).directory()&&read(work+"/marker.txt")==marker,"keep did not preserve the worktree and original data");
        const auto modelCalls=calls;const auto messageCount=engine.session(session.id).messages.size();
        require(!engine.runWorktreeTool(session.id,"EnterWorktree",{{"name","native"}}).isError,"Host could not resume owned worktree");
        require(!engine.runWorktreeTool(session.id,"ExitWorktree",{{"action","remove"}}).isError&&!iiFileProvider::fsio::PathInfo(path).exists(),"Host could not remove clean owned worktree");
        require(engine.session(session.id).messages.size()==messageCount,"Host worktree control changed transcript");
        const ii::json::Object report{{"passed",true},{"model",uri},{"model_requests_unmodified",true},{"marker",marker},{"answer",a::toJson(result)},
            {"tools",modelCalls},{"original_preserved",true},{"host_resume_remove",true},{"host_transcript_unchanged",true}};
        std::cout<<ii::json::serialize(report).data()<<std::endl;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}return 0;
}
