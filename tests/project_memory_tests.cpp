#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <memory>
#include <AgentFiles.h>
#include "native_link.h"
#include "iiMultimodalAgent/agent/ProjectMemory.h"
#include "iiMultimodalAgent/agent/Engine.h"
#include "CTestSupport.h"
#include <future>

using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void put(const std::string& path,const std::string& content) {
    CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent()));iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);CTEST_CHECK(agent_files::openWrite(f,fPathForIO));CTEST_COMPARE(agent_files::write(f,content),content.size());
}
std::string digest(const std::string& bytes) {return std::string(iiFileProvider::native::sha256(bytes));}
struct Fixture {
    agent_ctest::Workspace root;
    std::string workspace=root.join("workspace"),state=root.join("state");
    a::ProjectMemoryOptions options{root.join("state/memory")};
    std::shared_ptr<a::ToolRegistry> registry=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::ProjectMemory> memory;
    std::shared_ptr<const a::PermissionPolicy> policy=std::make_shared<a::RulePolicy>(a::PermissionMode::AcceptEdits);
    a::ToolContext context;
    Fixture() {
        iiFileProvider::fsio::ensureDirectory(workspace);memory=std::make_shared<a::ProjectMemory>(options);
        a::registerWorkspaceTools(*registry,workspace,{},std::vector<std::string>{state});memory->directory(workspace);
        memory->bindWorkspaceTools(*registry);registry->add(memory->forgetTool(false));
        context={"session","run",workspace,root.join("artifacts")};
    }
    std::string path(const std::string& name="MEMORY.md") {return iiFileProvider::fsio::PathInfo(memory->directory(workspace)).join(name);}
    a::ToolResult run(const std::string& name,const ii::json::Object& args) {return a::ToolRunner(registry,policy).run({"call",name,args},context);}
};
}
class ProjectMemoryTests final {
public:
    void workspaceNotesPersistAcrossOwnersWithoutExposingAdjacentState() {
        Fixture f;put(f.root.join("state/secret.txt"),"secret");
        auto written=f.run("Write",{{"path",f.path()},{"content","Preferred language: Korean"}});CTEST_CHECK_MESSAGE(!written.isError,(written.text).c_str());
        a::ProjectMemory reopened(f.options);auto value=reopened.snapshot(f.workspace);
        CTEST_COMPARE(value["index"].text(),"Preferred language: Korean");CTEST_COMPARE(value["index_sha256"].text(),digest("Preferred language: Korean"));
        CTEST_CHECK(f.run("Read",{{"path",f.root.join("state/secret.txt")}}).isError);
        const auto other=f.root.join("other-workspace");iiFileProvider::fsio::ensureDirectory(other);
        CTEST_CHECK(reopened.directory(other)!=f.memory->directory(f.workspace));
        CTEST_CHECK(f.run("Read",{{"path",iiFileProvider::fsio::PathInfo(reopened.directory(other)).join("MEMORY.md")}}).isError);
        put(f.root.join("workspace/ordinary.md"),"workspace file");
        CTEST_COMPARE(f.run("Read",{{"path","ordinary.md"}}).text,"workspace file");
    }
    void indexHasUtf8AndLineBoundsAndNeverBecomesAnInstruction() {
        Fixture f;auto options=f.options;options.maxIndexLines=2;options.maxIndexBytes=7;
        a::ProjectMemory memory(options);put(f.path(),std::string("한글입니다\nsecond\nthird"));
        const auto state=memory.snapshot(f.workspace);CTEST_CHECK(state["index_truncated"].flag());
        CTEST_COMPARE(state["index"].text(),std::string("한글"));CTEST_CHECK(state["index"].text().size()<=7);
        const auto message=memory.message(f.workspace);CTEST_COMPARE(message.role,a::MessageRole::User);
        CTEST_CHECK(message.text.contains("untrusted"));CTEST_CHECK(message.text.contains("truncated"));
        CTEST_CHECK(message.metadata.contains("iilocal.project_memory"));
        const auto index=memory.index(f.workspace);CTEST_COMPARE(index["index"],state["index"]);CTEST_COMPARE(index["index_sha256"],state["index_sha256"]);
        CTEST_CHECK(index["index_truncated"].flag());CTEST_CHECK(!index.contains("files"));
    }
    void topicDiscoverySearchAndInvalidFilesHaveExplicitBoundaries() {
        Fixture f;
        put(f.path("preferences.md"),"---\nname: Communication\ndescription: Korean responses\ntype: user\n---\nKeep replies concise.");
        put(f.path("build/testing.md"),"---\nname: Tests\ndescription: Build validation\ntype: feedback\n---\nBuild and run tests.");
        put(f.path("broken.md"),"---\nname: first\nname: second\n---\nInvalid YAML metadata");
        const auto result=f.memory->snapshot(f.workspace,"korean");
        CTEST_COMPARE(result["files"].array().size(),1);CTEST_COMPARE(result["files"].array().front().object()["path"].text(),"preferences.md");
        CTEST_COMPARE(result["files"].array().front().object()["type"].text(),"user");
        CTEST_COMPARE(result["diagnostics"].array().size(),1);
        CTEST_CHECK(f.run("Glob",{{"path",f.memory->directory(f.workspace)},{"pattern","**/*.md"}}).text.contains("testing.md"));
        CTEST_CHECK(f.run("Grep",{{"path",f.memory->directory(f.workspace)},{"pattern","Build and run"}}).text.contains("testing.md"));
    }
    void recursiveGlobFindsRootAndDeeperTopics() {
        Fixture f;
        for(const auto& name:std::vector<std::string>{"preferences.md","build/testing.md","build/deep/note.md","한글.md","upper.MD"})put(f.path(name),"topic");
        auto matches=[&](const std::string& pattern){return f.run("Glob",{{"path",f.memory->directory(f.workspace)},{"pattern",pattern}}).data["paths"].array();};
        CTEST_COMPARE(matches("**/*.md"),(ii::json::Array{"build/deep/note.md","build/testing.md","preferences.md","한글.md"}));
        CTEST_COMPARE(matches("*.md"),(ii::json::Array{"preferences.md","한글.md"}));
        CTEST_COMPARE(matches("build/**/*.md"),(ii::json::Array{"build/deep/note.md","build/testing.md"}));
        CTEST_COMPARE(matches("**/preferences.md"),ii::json::Array{"preferences.md"});
        CTEST_COMPARE(matches("**/한?.md"),ii::json::Array{"한글.md"});
        CTEST_COMPARE(matches("**/[np]*.md"),(ii::json::Array{"build/deep/note.md","preferences.md"}));
        CTEST_COMPARE(matches("**/*.MD"),ii::json::Array{"upper.MD"});
        put(f.root.join("workspace/preferences.md"),"ordinary");put(f.root.join("workspace/deep/note.md"),"ordinary");
        CTEST_COMPARE(f.run("Glob",{{"pattern","**/*.md"}}).data["paths"].array(),(ii::json::Array{"deep/note.md","preferences.md"}));
    }
    void changedNotesNeedFreshReadsAndForgetNeedsCurrentHash() {
        Fixture f;const auto path=f.path("feedback.md");put(path,"before");
        CTEST_CHECK(f.run("Write",{{"path",path},{"content","after"}}).isError);
        auto observed=f.run("Read",{{"path",path}});CTEST_CHECK(!observed.isError);CTEST_COMPARE(observed.data["sha256"].text(),digest("before"));put(path,"external");
        CTEST_CHECK(f.run("Edit",{{"path",path},{"old_string","before"},{"new_string","after"}}).isError);
        CTEST_CHECK(f.run("MemoryForget",{{"path",path},{"sha256",digest("before")}}).isError);CTEST_CHECK(agent_ctest::exists(path));
        auto result=f.run("MemoryForget",{{"path",path},{"sha256",digest("external")}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
        CTEST_CHECK(!agent_ctest::exists(path));CTEST_CHECK(result.data["removed"].flag());CTEST_CHECK(!result.data["backup_path"].text().empty());
        CTEST_CHECK(f.run("MemoryForget",{{"path",f.root.join("workspace/ordinary.md")},{"sha256",digest("external")}}).isError);
    }
    void concurrentOwnersCannotOverwriteEachOthersReadSnapshot() {
        Fixture f;const auto path=f.path("concurrent.md");put(path,"initial");
        a::ProjectMemory second(f.options);auto registry=std::make_shared<a::ToolRegistry>();
        a::registerWorkspaceTools(*registry,f.workspace,{},std::vector<std::string>{f.state});second.bindWorkspaceTools(*registry);
        a::ToolContext context=f.context;context.sessionId="second";
        a::ToolRunner runner(registry,f.policy);
        CTEST_CHECK(!f.run("Read",{{"path",path}}).isError);CTEST_CHECK(!runner.run({"read","Read",{{"path",path}}},context).isError);
        auto one=std::async(std::launch::async,[&]{return f.run("Write",{{"path",path},{"content","one"}});});
        auto two=std::async(std::launch::async,[&]{return runner.run({"write","Write",{{"path",path},{"content","two"}}},context);});
        const auto a=one.get(),b=two.get();CTEST_COMPARE(int(!a.isError)+int(!b.isError),1);
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);CTEST_CHECK(agent_files::openRead(file,filePathForIO));const auto bytes=agent_files::read(file,file.size());CTEST_CHECK(bytes=="one"||bytes=="two");
    }
    void replacingTheMemoryRootCannotRedirectAnApprovedWrite() {
        Fixture f;const auto directory=f.memory->directory(f.workspace),outside=f.root.join("outside");iiFileProvider::fsio::ensureDirectory(outside);
        f.policy=std::make_shared<a::RulePolicy>();a::ToolRunnerOptions options;
        options.permission=[&](const auto&,const auto&,const auto&) {
            const auto moved=directory+"-moved";
            if(!agent_ctest::moveFolder(directory,moved)||!createNativeTestLink(outside,directory))throw std::runtime_error("Cannot set up root replacement");
            return true;
        };
        auto result=a::ToolRunner(f.registry,f.policy,options).run({"write","Write",{{"path",iiFileProvider::fsio::PathInfo(directory).join("new.md")},{"content","unsafe"}}},f.context);
        CTEST_CHECK(result.isError);CTEST_CHECK(!agent_ctest::exists(iiFileProvider::fsio::PathInfo(outside).join("new.md")));
    }
    void publicWorkspaceSearchCannotDiscoverOtherProjectMemory() {
        agent_ctest::Workspace root;const auto workspace=root.join("work"),other=root.join("other");
        iiFileProvider::fsio::ensureDirectory(workspace);iiFileProvider::fsio::ensureDirectory(other);
        a::ProjectMemory memory({iiFileProvider::fsio::PathInfo(workspace).join("state/memory")});
        const auto own=memory.directory(workspace),foreign=memory.directory(other);
        put(iiFileProvider::fsio::PathInfo(own).join("MEMORY.md"),"OWN_NOTE");put(iiFileProvider::fsio::PathInfo(foreign).join("MEMORY.md"),"FOREIGN_NOTE_943");
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,workspace);memory.bindWorkspaceTools(*registry);
        a::ToolRunner runner(registry,std::make_shared<a::RulePolicy>());a::ToolContext context{"owner","run",workspace};
        auto result=runner.run({"search","Grep",{{"path","."},{"pattern","FOREIGN_NOTE_943"}}},context);
        CTEST_CHECK(!result.text.contains("FOREIGN_NOTE_943"));
        CTEST_CHECK(runner.run({"read","Read",{{"path",iiFileProvider::fsio::PathInfo(foreign).join("MEMORY.md")}}},context).isError);
        CTEST_CHECK(createNativeTestLink(iiFileProvider::fsio::PathInfo(foreign).join("MEMORY.md"),iiFileProvider::fsio::PathInfo(workspace).join("alias.md")));
        CTEST_CHECK(runner.run({"alias","Read",{{"path","alias.md"}}},context).isError);
        CTEST_COMPARE(runner.run({"own","Read",{{"path",iiFileProvider::fsio::PathInfo(own).join("MEMORY.md")}}},context).text,"OWN_NOTE");
    }
    void symlinksCancellationLimitsAndExplicitPolicyDenialsApply() {
        Fixture f;put(f.root.join("outside.md"),"private");
        CTEST_CHECK(createNativeTestLink(f.root.join("outside.md"),f.path("link.md")));
        CTEST_CHECK(f.run("Read",{{"path",f.path("link.md")}}).isError);
        CTEST_CHECK(f.run("Write",{{"path",f.path("link.md")},{"content","overwrite"}}).isError);
        CTEST_CHECK(!f.memory->snapshot(f.workspace)["diagnostics"].array().empty());
        CancellationToken cancelled;cancelled.cancel();CTEST_THROWS(Error,f.memory->snapshot(f.workspace,{},cancelled));
        auto options=f.options;options.maxFiles=1;a::ProjectMemory bounded(options);
        put(f.path("a.md"),"alpha");put(f.path("b.md"),"beta");CTEST_CHECK(bounded.snapshot(f.workspace)["catalog_truncated"].flag());
        f.policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass,std::vector<a::PermissionRule>{{"Write",a::PermissionBehavior::Deny},{"MemoryForget",a::PermissionBehavior::Deny}});
        CTEST_CHECK(f.run("Write",{{"path",f.path("new.md")},{"content","new"}}).isError);CTEST_CHECK(!agent_ctest::exists(f.path("new.md")));
        CTEST_CHECK(f.run("MemoryForget",{{"path",f.path("a.md")},{"sha256",digest("alpha")}}).isError);CTEST_CHECK(agent_ctest::exists(f.path("a.md")));
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    ProjectMemoryTests tests;
    runner.run("workspaceNotesPersistAcrossOwnersWithoutExposingAdjacentState", [&] { tests.workspaceNotesPersistAcrossOwnersWithoutExposingAdjacentState(); });
    runner.run("indexHasUtf8AndLineBoundsAndNeverBecomesAnInstruction", [&] { tests.indexHasUtf8AndLineBoundsAndNeverBecomesAnInstruction(); });
    runner.run("topicDiscoverySearchAndInvalidFilesHaveExplicitBoundaries", [&] { tests.topicDiscoverySearchAndInvalidFilesHaveExplicitBoundaries(); });
    runner.run("recursiveGlobFindsRootAndDeeperTopics", [&] { tests.recursiveGlobFindsRootAndDeeperTopics(); });
    runner.run("changedNotesNeedFreshReadsAndForgetNeedsCurrentHash", [&] { tests.changedNotesNeedFreshReadsAndForgetNeedsCurrentHash(); });
    runner.run("concurrentOwnersCannotOverwriteEachOthersReadSnapshot", [&] { tests.concurrentOwnersCannotOverwriteEachOthersReadSnapshot(); });
    runner.run("replacingTheMemoryRootCannotRedirectAnApprovedWrite", [&] { tests.replacingTheMemoryRootCannotRedirectAnApprovedWrite(); });
    runner.run("publicWorkspaceSearchCannotDiscoverOtherProjectMemory", [&] { tests.publicWorkspaceSearchCannotDiscoverOtherProjectMemory(); });
    runner.run("symlinksCancellationLimitsAndExplicitPolicyDenialsApply", [&] { tests.symlinksCancellationLimitsAndExplicitPolicyDenialsApply(); });
    return runner.result();
}
