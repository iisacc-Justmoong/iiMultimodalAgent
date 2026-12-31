#include "ChildFixture.h"
#include <algorithm>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <filesystem>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/Worktrees.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/PermissionSettings.h>
#include <iiMultimodalAgent/agent/ShellTasks.h>
#include "CTestSupport.h"
#include "EventWait.h"
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
std::string shellWorkspacePath(std::string path) {
#ifdef _WIN32
    path = iiFileProvider::fsio::text(iiFileProvider::fsio::path(path));
    if (path.size() >= 3 && path[1] == ':') return "/" + ii::core::ascii_lower(path.substr(0,1)) + path.substr(2);
#endif
    return path;
}

std::string git(const std::string& root,std::vector<std::string> args) {
    const auto result=agent_ctest::run("git",args,root);
        if(result.code!=0)throw std::runtime_error("Fixture git failed: "+result.diagnostic);
        return ii::core::trim_ascii(result.output);
}
void write(const std::string& path,const std::string& bytes) {
    iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(f,fPathForIO)||agent_files::write(f,bytes)!=bytes.size())throw std::runtime_error("fixture write");
}
struct Fixture {
    agent_ctest::Workspace root;
    std::string repo=root.join("repo"),state=root.join("state");
    a::ToolContext context;a::WorktreeOptions options;
    Fixture(){iiFileProvider::fsio::ensureDirectory(repo);git(repo,{"init","-q","-b","main"});git(repo,{"config","user.name","Fixture"});git(repo,{"config","user.email","fixture@example.invalid"});
        write(repo+"/main.cpp","int original=1;\n");git(repo,{"add","main.cpp"});git(repo,{"commit","-qm","initial"});
        context.sessionId="owner";context.workingDirectory=repo;options.directory=root.join("worktrees");options.fetchMissingBase=false;}
};
}
class WorktreeTests {
public:
 void realGitEnterKeepAndResumePreserveTheOriginalCheckout(){
    Fixture f;const auto cwd=iiFileProvider::fsio::text(std::filesystem::current_path());a::Worktrees worktrees(f.state,f.options);
    const auto created=worktrees.enter({{"name","user/feature"}},f.context);CTEST_CHECK(!created.isError);
    const auto path=created.data["worktreePath"].text();CTEST_CHECK(iiFileProvider::fsio::PathInfo(path+"/.git").regular());
    CTEST_COMPARE(git(path,{"branch","--show-current"}),std::string("worktree-user+feature"));
    CTEST_COMPARE(worktrees.view(f.context).directory,path);CTEST_COMPARE(iiFileProvider::fsio::text(std::filesystem::current_path()),cwd);
    write(path+"/main.cpp","int isolated=2;\n");
    const auto kept=worktrees.exit({{"action","keep"}},f.context);CTEST_CHECK(!kept.isError);CTEST_CHECK(iiFileProvider::fsio::PathInfo(path).directory());
    CTEST_COMPARE(worktrees.view(f.context).directory,f.repo);CTEST_COMPARE(git(f.repo,{"status","--porcelain"}),std::string());
    const auto resumed=worktrees.enter({{"name","user/feature"}},f.context);CTEST_COMPARE(resumed.data["worktreePath"].text(),path);
    a::Worktrees reopened(f.state,f.options);CTEST_COMPARE(reopened.view(f.context).directory,path);
 }
 void removeRequiresDiscardForFilesAndNewCommits(){
    Fixture f;a::Worktrees worktrees(f.state,f.options);const auto path=worktrees.enter({{"name","dirty"}},f.context).data["worktreePath"].text();
    write(path+"/new.txt","valuable\n");CTEST_THROWS(Error,worktrees.exit({{"action","remove"}},f.context));CTEST_CHECK(iiFileProvider::fsio::PathInfo(path+"/new.txt").exists());
    git(path,{"add","new.txt"});git(path,{"commit","-qm","isolated change"});CTEST_THROWS(Error,worktrees.exit({{"action","remove"}},f.context));
    const auto removed=worktrees.exit({{"action","remove"},{"discard_changes",true}},f.context);
    CTEST_COMPARE(removed.data["discardedCommits"].int32(),1);CTEST_CHECK(!iiFileProvider::fsio::PathInfo(path).exists());
    CTEST_COMPARE(git(f.repo,{"branch","--list","worktree-dirty"}),std::string());CTEST_COMPARE(worktrees.view(f.context).directory,f.repo);
 }
 void ownershipCollisionsAndInvalidNamesCannotDeleteOtherWork(){
    Fixture f;a::Worktrees worktrees(f.state,f.options);
    for(const auto& name:{"../bad","/absolute","a//b","a+other","a/..","a..b","a.",""})CTEST_THROWS(Error,worktrees.enter({{"name",name}},f.context));
    git(f.repo,{"branch","worktree-existing"});CTEST_THROWS(Error,worktrees.enter({{"name","existing"}},f.context));
    const auto path=worktrees.enter({{"name","owner-only"}},f.context).data["worktreePath"].text();
    auto other=f.context;other.sessionId="other";
    CTEST_THROWS(Error,worktrees.enter({{"name","owner-only"}},other));
    CTEST_THROWS(Error,worktrees.exit({{"action","remove"},{"discard_changes",true}},other));
    CTEST_CHECK(iiFileProvider::fsio::PathInfo(path).directory());CTEST_CHECK(!git(f.repo,{"branch","--list","worktree-existing"}).empty());
 }
 void failedCreationAndMissingWorktreeCanReturnWithoutDeletingData(){
    Fixture f;auto options=f.options;options.create=[](const std::string&,const a::ToolContext&)->std::string{throw Error(ErrorCode::Cancelled,"creation cancelled");};
    a::Worktrees failing(f.root.join("failed-state"),options);CTEST_THROWS(Error,failing.enter({{"name","cancelled"}},f.context));
    const auto status=failing.status(f.context);CTEST_CHECK(!status["active"].flag());CTEST_COMPARE(status["retained"].array().front().object()["phase"].text(),"failed");
    a::Worktrees worktrees(f.state,f.options);const auto path=worktrees.enter({{"name","missing"}},f.context).data["worktreePath"].text();
    git(f.repo,{"worktree","remove",path});CTEST_CHECK(worktrees.status(f.context)["recoveryRequired"].flag());
    CTEST_CHECK(!worktrees.exit({{"action","keep"}},f.context).isError);CTEST_COMPARE(worktrees.view(f.context).directory,f.repo);
 }
 void preparedOperationsCannotReuseChangedStateOrDiscardNewContents(){
    Fixture f;a::Worktrees worktrees(f.state,f.options);
    const auto pending=worktrees.enterTool().prepare({},f.context);CTEST_CHECK(!pending.definition.metadata["worktree_name"].text().empty());
    const auto path=worktrees.enter({{"name","other"}},f.context).data["worktreePath"].text();CTEST_THROWS(Error,pending.execute());
    const auto removal=worktrees.exitTool().prepare({{"action","remove"},{"discard_changes",true}},f.context);
    write(path+"/new.txt","arrived after preview");CTEST_THROWS(Error,removal.execute());CTEST_CHECK(iiFileProvider::fsio::PathInfo(path+"/new.txt").exists());
    git(f.repo,{"worktree","lock",path});CTEST_THROWS(Error,worktrees.exit({{"action","remove"},{"discard_changes",true}},f.context));
    CTEST_CHECK(worktrees.status(f.context)["active"].flag());git(f.repo,{"worktree","unlock",path});
 }
 void removalPreviewRequiresACompleteGitSnapshot(){
    Fixture f;a::Worktrees worktrees(f.state,f.options);const auto path=worktrees.enter({{"name","large"}},f.context).data["worktreePath"].text();
    iiFileProvider::native::Device large(false); const auto largePathForIO=iiFileProvider::fsio::path(path+"/large.bin");CTEST_CHECK(agent_files::openWrite(large,largePathForIO));CTEST_CHECK(large.resize(65LL*1024*1024));large.close();
    const auto status=worktrees.status(f.context);CTEST_CHECK(!status["changesKnown"].flag());CTEST_CHECK(status["recoveryRequired"].flag());
    CTEST_THROWS(Error,worktrees.exitTool().prepare({{"action","remove"},{"discard_changes",true}},f.context));
    CTEST_CHECK(iiFileProvider::fsio::PathInfo(path+"/large.bin").exists());CTEST_CHECK(!worktrees.exitTool().prepare({{"action","keep"}},f.context).execute().isError);
    CTEST_COMPARE(worktrees.view(f.context).directory,f.repo);CTEST_CHECK(iiFileProvider::fsio::PathInfo(path).directory());
 }
 void sparseCheckoutAndWhitespacePathsRetainTheOriginalChanges(){
    Fixture f;const auto renamed=f.root.join(
#ifdef _WIN32
        "repo with space"
#else
        "repo with space "
#endif
    );CTEST_CHECK(agent_ctest::moveFolder(f.repo,renamed));f.repo=renamed;f.context.workingDirectory=f.repo;
    iiFileProvider::fsio::ensureDirectory(f.repo+"/one");iiFileProvider::fsio::ensureDirectory(f.repo+"/two");write(f.repo+"/one/a.txt","selected");write(f.repo+"/two/b.txt","excluded");
    git(f.repo,{"add","."});git(f.repo,{"commit","-qm","folders"});write(f.repo+"/main.cpp","original uncommitted work");write(f.repo+"/untracked.txt","original untracked work");
    f.options.sparsePaths={"one"};a::Worktrees worktrees(f.state,f.options);const auto path=worktrees.enter({{"name","sparse"}},f.context).data["worktreePath"].text();
    CTEST_CHECK(iiFileProvider::fsio::PathInfo(path+"/one/a.txt").exists());CTEST_CHECK(!iiFileProvider::fsio::PathInfo(path+"/two/b.txt").exists());CTEST_CHECK(!iiFileProvider::fsio::PathInfo(path+"/untracked.txt").exists());
    CTEST_CHECK(!worktrees.exit({{"action","remove"}},f.context).isError);CTEST_CHECK(git(f.repo,{"status","--porcelain"}).contains("untracked.txt"));
 }
 void nonGitAdaptersAreOwnerBoundAndRemovalMustActuallySucceed(){
    Fixture f;const auto hookRoot=f.root.join("hook-work");iiFileProvider::fsio::ensureDirectory(hookRoot);write(hookRoot+"/valuable","data");
    f.options.create=[hookRoot](const std::string&,const a::ToolContext&){return hookRoot;};f.options.remove=[](const std::string&,const a::ToolContext&){};
    a::Worktrees worktrees(f.state,f.options);worktrees.enter({{"name","hook"}},f.context);CTEST_CHECK(!worktrees.status(f.context)["changesKnown"].flag());
    CTEST_THROWS(Error,worktrees.exit({{"action","remove"}},f.context));CTEST_THROWS(Error,worktrees.exit({{"action","remove"},{"discard_changes",true}},f.context));
    CTEST_CHECK(worktrees.status(f.context)["active"].flag());CTEST_CHECK(iiFileProvider::fsio::PathInfo(hookRoot+"/valuable").exists());worktrees.exit({{"action","keep"}},f.context);
 }
 void cachedRemoteBaseAndChangedFileContentAreBound(){
    Fixture f;git(f.repo,{"update-ref","refs/remotes/origin/main","HEAD"});git(f.repo,{"symbolic-ref","refs/remotes/origin/HEAD","refs/remotes/origin/main"});
    write(f.repo+"/later.txt","local commit");git(f.repo,{"add","later.txt"});git(f.repo,{"commit","-qm","local ahead"});
    a::Worktrees worktrees(f.state,f.options);const auto path=worktrees.enter({{"name","remote"}},f.context).data["worktreePath"].text();CTEST_CHECK(!iiFileProvider::fsio::PathInfo(path+"/later.txt").exists());
    write(path+"/main.cpp","before preview");const auto prepared=worktrees.exitTool().prepare({{"action","remove"},{"discard_changes",true}},f.context);
    write(path+"/main.cpp","after! preview");CTEST_THROWS(Error,prepared.execute());CTEST_CHECK(iiFileProvider::fsio::PathInfo(path).exists());
 }
 void boundScopesReloadSettingsAndExpireReadsWithoutGrantingTheOriginalRoot(){
    Fixture f;write(f.repo+"/host-private.txt","private");git(f.repo,{"add","host-private.txt"});git(f.repo,{"commit","-qm","private fixture"});
    iiFileProvider::fsio::ensureDirectory(f.root.join("extra"));iiFileProvider::fsio::ensureDirectory(f.options.directory+"/extra");
    auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,f.repo,{}, {f.repo+"/host-private.txt"});
    a::PermissionSettingsOptions config;config.workingDirectory=f.repo;config.additionalDirectories={"../extra"};config.fallbackMode=a::PermissionMode::Bypass;auto policy=std::make_shared<a::SettingsPermissionPolicy>(config);a::ToolRunner runner(registry,policy);
    CTEST_CHECK(!runner.run({"read","Read",{{"path","main.cpp"}}},f.context).isError);
    a::Worktrees worktrees(f.state,f.options);const auto path=worktrees.enter({{"name","settings"}},f.context).data["worktreePath"].text();
    auto scope=f.context;scope.workingDirectory=path;CTEST_CHECK(runner.run({"unbound","Read",{{"path","main.cpp"}}},scope).isError);
    scope.originalWorkingDirectory=f.repo;scope.workspaceRevision=worktrees.view(f.context).revision;
    CTEST_CHECK(!runner.run({"bound","Read",{{"path","main.cpp"}}},scope).isError);CTEST_CHECK(runner.run({"outside","Read",{{"path",f.repo+"/main.cpp"}}},scope).isError);
    CTEST_CHECK(runner.run({"private","Read",{{"path","host-private.txt"}}},scope).isError);
    CTEST_CHECK(std::ranges::contains(policy->workingDirectories(scope), f.root.join("extra")));CTEST_CHECK(!std::ranges::contains(policy->workingDirectories(scope), f.options.directory+"/extra"));
    iiFileProvider::fsio::ensureDirectory(path+"/.claude");write(path+"/.claude/settings.json",R"json({"permissions":{"deny":["Read(main.cpp)"]}})json");
    CTEST_CHECK(runner.run({"denied","Read",{{"path","main.cpp"}}},scope).isError);CTEST_COMPARE(policy->describe(scope)["working_directories"].array().front().text(),path);
    worktrees.exit({{"action","keep"}},f.context);scope.workingDirectory=f.repo;scope.workspaceRevision=worktrees.view(f.context).revision;
    CTEST_CHECK(runner.run({"old-read","Write",{{"path","main.cpp"},{"content","must not write"}}},scope).isError);
    CTEST_CHECK(!runner.run({"fresh","Read",{{"path","main.cpp"}}},scope).isError);
 }
 void engineSwitchesFilesShellPolicyAndPromptInsideOneToolBatch(){
    class Model:public a::Model {public:int turns=0;std::string path;a::ModelReply generate(const a::ModelRequest&,const CancellationToken&,const std::function<bool(const std::string&)>&)override {
        if(turns++==0)return {{},{{"enter","EnterWorktree",{{"name","batch"}}},{"read","Read",{{"path","main.cpp"}}},
            {"write","Write",{{"path","main.cpp"},{"content","isolated change"}}},{"shell","Bash",{{"command","pwd; cat main.cpp"}}},
            {"keep","ExitWorktree",{{"action","keep"}}},{"original","Write",{{"path","original-only.txt"},{"content","original workspace"}}}},{1,1}};
        return {"DONE",{},{1,1}};
    }};
    Fixture f;auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,f.repo);
    a::PermissionSettingsOptions settings;settings.workingDirectory=f.repo;settings.fallbackMode=a::PermissionMode::Bypass;
    auto policy=std::make_shared<a::SettingsPermissionPolicy>(settings);a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=f.state;options.worktrees=f.options;options.worktrees.enabled=true;options.worktrees.deferred=false;options.projectMemoryEnabled=true;options.memoryRecall.enabled=false;options.memoryExtraction.enabled=false;
    a::Engine engine(model,registry,policy,options);const auto session=engine.createSession("fixture",f.repo);const auto result=engine.run({session.id,"Create an isolated worktree, edit and leave keeping it."}).result.get();
    CTEST_CHECK_MESSAGE(result.status==a::RunStatus::Completed,(result.errorMessage).c_str());CTEST_COMPARE(result.text,"DONE");
    const auto history=engine.session(session.id);for(const auto& message:history.messages)if(message.role==a::MessageRole::Tool)CTEST_CHECK_MESSAGE(!message.isError,(message.text).c_str());
    iiFileProvider::native::Device original(false); const auto originalPathForIO=iiFileProvider::fsio::path(f.repo+"/main.cpp");CTEST_CHECK(agent_files::openRead(original,originalPathForIO));CTEST_COMPARE(agent_files::read(original,original.size()),std::string("int original=1;\n"));
    const auto path=f.options.directory+"/batch";iiFileProvider::native::Device changed(false); const auto changedPathForIO=iiFileProvider::fsio::path(path+"/main.cpp");CTEST_CHECK(agent_files::openRead(changed,changedPathForIO));CTEST_COMPARE(agent_files::read(changed,changed.size()),std::string("isolated change"));
    bool shell=false;for(const auto& message:history.messages)if(message.toolCallId=="shell"){shell=true;CTEST_CHECK(message.text.contains(shellWorkspacePath(path)));CTEST_CHECK(message.text.contains("isolated change"));}CTEST_CHECK(shell);
    CTEST_CHECK(iiFileProvider::fsio::PathInfo(f.repo+"/original-only.txt").exists());CTEST_CHECK(!iiFileProvider::fsio::PathInfo(path+"/original-only.txt").exists());CTEST_COMPARE(engine.sessionMetadata(session.id).workingDirectory,f.repo);
 }
 void sessionEndHooksObserveTheCurrentWorktree(){
    class Model:public a::Model {public:a::ModelReply generate(const a::ModelRequest&,const CancellationToken&,const std::function<bool(const std::string&)>&)override{return {"READY",{},{1,1}};}};
    Fixture f;auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=f.state;options.worktrees=f.options;options.worktrees.enabled=true;
    std::string cwd,snapshot;options.hooks.push_back([&](const a::HookInput& input,const CancellationToken&){if(input.kind==a::HookKind::SessionEnd){cwd=input.context["cwd"].text();if(input.modelContext&&input.modelContext->session)snapshot=input.modelContext->session->workingDirectory;}return a::HookResult{};});
    a::Engine engine(std::make_shared<Model>(),registry,policy,options);const auto id=engine.createSession("fixture",f.repo).id;
    CTEST_COMPARE(engine.run({id,"Start"}).result.get().text,std::string("READY"));const auto entered=engine.runWorktreeTool(id,"EnterWorktree",{{"name","end-hook"}});
    CTEST_CHECK_MESSAGE(!entered.isError,(entered.text).c_str());const auto path=entered.data["worktreePath"].text();engine.endSession(id);
    CTEST_COMPARE(cwd,path);CTEST_COMPARE(snapshot,path);CTEST_CHECK(engine.worktreeStatus(id)["active"].flag());
 }
 void engineResumeAndBackgroundShellUseTheOwnedWorkspace(){
    class Model:public a::Model {public:a::ModelReply generate(const a::ModelRequest&,const CancellationToken&,const std::function<bool(const std::string&)>&)override{return {"DONE",{},{1,1}};}};
    Fixture f;auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();auto shells=std::make_shared<a::ShellTasks>(f.repo,f.root.join("shells"));a::registerWorkspaceTools(*registry,f.repo,shells);
    auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=f.state;options.worktrees=f.options;options.worktrees.enabled=true;
    std::string id,path;
    {a::Engine engine(model,registry,policy,options);id=engine.createSession("fixture",f.repo).id;auto entered=engine.runWorktreeTool(id,"EnterWorktree",{{"name","persistent"}});CTEST_CHECK_MESSAGE(!entered.isError,(entered.text).c_str());path=entered.data["worktreePath"].text();
     CTEST_COMPARE(engine.session(id).workingDirectory,path);CTEST_COMPARE(engine.sessionMetadata(id).workingDirectory,f.repo);CTEST_THROWS(Error,engine.clearSession(id));
     auto child=engine.forkSession(id);CTEST_COMPARE(child.workingDirectory,f.repo);CTEST_CHECK(!engine.worktreeStatus(child.id)["active"].flag());
     a::ToolContext context{id,{},f.repo};auto scope=engine.bindWorkspaceContext(context);auto task=shells->start(context,"pwd",{},10000);scope.reset();
     const auto output=shells->output(id,task["task_id"].text());CTEST_CHECK_MESSAGE(ii::json::serialize(output).contains(shellWorkspacePath(path)),ii::json::serialize(output).data());
     auto running=engine.runShellTool(id,"Bash",{{"command","sleep 30"},{"run_in_background",true}});CTEST_CHECK_MESSAGE(!running.isError,(running.text).c_str());
     auto removal=engine.runWorktreeTool(id,"ExitWorktree",{{"action","remove"}});CTEST_CHECK(removal.isError);CTEST_CHECK(iiFileProvider::fsio::PathInfo(path).exists());
     CTEST_CHECK(!engine.runShellTool(id,"TaskStop",{{"task_id",running.data["task_id"]}}).isError);}
    {a::Engine engine(model,registry,policy,options);CTEST_COMPARE(engine.session(id).workingDirectory,path);auto result=engine.run({id,"Resume"}).result.get();CTEST_CHECK(result.status==a::RunStatus::Completed);
     CTEST_CHECK(!engine.runWorktreeTool(id,"ExitWorktree",{{"action","remove"}}).isError);CTEST_COMPARE(engine.session(id).workingDirectory,f.repo);CTEST_CHECK(!iiFileProvider::fsio::PathInfo(path).exists());}
 }
 void ignoredFilesAndChangedBranchAreProtected(){
    Fixture f;a::Worktrees worktrees(f.state,f.options);const auto path=worktrees.enter({{"name","ignored"}},f.context).data["worktreePath"].text();
    write(path+"/.gitignore","cache/\n");git(path,{"add",".gitignore"});git(path,{"commit","-qm","ignore cache"});
    iiFileProvider::fsio::ensureDirectory(path+"/cache");write(path+"/cache/data.bin","keep me");
    CTEST_CHECK(worktrees.status(f.context)["changedFiles"].int32()>0);
    CTEST_THROWS(Error,worktrees.exit({{"action","remove"}},f.context));
    git(path,{"checkout","-qb","unrelated"});CTEST_THROWS(Error,worktrees.exit({{"action","remove"},{"discard_changes",true}},f.context));
    CTEST_CHECK(iiFileProvider::fsio::PathInfo(path+"/cache/data.bin").exists());
 }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    WorktreeTests tests;
    runner.run("realGitEnterKeepAndResumePreserveTheOriginalCheckout", [&] { tests.realGitEnterKeepAndResumePreserveTheOriginalCheckout(); });
    runner.run("removeRequiresDiscardForFilesAndNewCommits", [&] { tests.removeRequiresDiscardForFilesAndNewCommits(); });
    runner.run("ownershipCollisionsAndInvalidNamesCannotDeleteOtherWork", [&] { tests.ownershipCollisionsAndInvalidNamesCannotDeleteOtherWork(); });
    runner.run("failedCreationAndMissingWorktreeCanReturnWithoutDeletingData", [&] { tests.failedCreationAndMissingWorktreeCanReturnWithoutDeletingData(); });
    runner.run("preparedOperationsCannotReuseChangedStateOrDiscardNewContents", [&] { tests.preparedOperationsCannotReuseChangedStateOrDiscardNewContents(); });
    runner.run("removalPreviewRequiresACompleteGitSnapshot", [&] { tests.removalPreviewRequiresACompleteGitSnapshot(); });
    runner.run("sparseCheckoutAndWhitespacePathsRetainTheOriginalChanges", [&] { tests.sparseCheckoutAndWhitespacePathsRetainTheOriginalChanges(); });
    runner.run("nonGitAdaptersAreOwnerBoundAndRemovalMustActuallySucceed", [&] { tests.nonGitAdaptersAreOwnerBoundAndRemovalMustActuallySucceed(); });
    runner.run("cachedRemoteBaseAndChangedFileContentAreBound", [&] { tests.cachedRemoteBaseAndChangedFileContentAreBound(); });
    runner.run("boundScopesReloadSettingsAndExpireReadsWithoutGrantingTheOriginalRoot", [&] { tests.boundScopesReloadSettingsAndExpireReadsWithoutGrantingTheOriginalRoot(); });
    runner.run("engineSwitchesFilesShellPolicyAndPromptInsideOneToolBatch", [&] { tests.engineSwitchesFilesShellPolicyAndPromptInsideOneToolBatch(); });
    runner.run("sessionEndHooksObserveTheCurrentWorktree", [&] { tests.sessionEndHooksObserveTheCurrentWorktree(); });
    runner.run("engineResumeAndBackgroundShellUseTheOwnedWorkspace", [&] { tests.engineResumeAndBackgroundShellUseTheOwnedWorkspace(); });
    runner.run("ignoredFilesAndChangedBranchAreProtected", [&] { tests.ignoredFilesAndChangedBranchAreProtected(); });
    return runner.result();
}
