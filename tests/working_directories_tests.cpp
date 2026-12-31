#include <algorithm>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <set>
#include <cstdint>
#include <AgentFiles.h>
#include "native_link.h"
#include "iiMultimodalAgent/agent/PermissionSettings.h"
#include "CTestSupport.h"
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void put(const std::string& path,const std::string& bytes) {
    if(!iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent()))throw std::runtime_error("mkdir fixture");
    iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(f,fPathForIO)||agent_files::write(f,bytes)!=bytes.size())throw std::runtime_error("write fixture");
}
void settings(const std::string& root,const ii::json::Array& directories) {
    put(root+"/.claude/settings.json",ii::json::serialize(ii::json::Object{{"permissions",ii::json::Object{
        {"additionalDirectories",directories},{"allow",ii::json::Array{"Write","Edit"}},{"defaultMode","dontAsk"}}}}));
}
}
class WorkingDirectoriesTests final {
public:
    void directorySourcesValidationAndLimits() {
        agent_ctest::Workspace base;const auto work=base.path()+"/work",extra=base.path()+"/shared",home=base.path()+"/home";
        CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(extra));CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(home));put(base.path()+"/file","file");
        settings(work,{"../shared","../shared/","../missing","../file",""});
        a::PermissionSettingsOptions options;options.workingDirectory=work;options.homeDirectory=home;options.additionalDirectories={"~/"};
        const auto snapshot=a::SettingsPermissionPolicy(options).snapshot();
        CTEST_CHECK(std::ranges::contains(snapshot.workingDirectories, extra));CTEST_CHECK(std::ranges::contains(snapshot.workingDirectories, home));
        CTEST_COMPARE(snapshot.additionalDirectories.size(),6);CTEST_CHECK(!std::ranges::contains(snapshot.unsupportedFeatures, "permissions.additionalDirectories"));
        std::set<std::string> statuses;for(const auto& value:snapshot.additionalDirectories)statuses.insert(value.object()["status"].text());
        for(const auto& status:{"active","already_covered","not_found","not_directory","empty"})CTEST_CHECK(statuses.contains(status));
        options.maxDirectories=1;CTEST_THROWS(Error,a::SettingsPermissionPolicy(options).snapshot());
        options.maxDirectories=128;options.homeDirectory.clear();CTEST_THROWS(Error,a::SettingsPermissionPolicy(options).snapshot());
        options.additionalDirectories.clear();CancellationToken token;token.cancel();
        CTEST_THROWS(Error,a::SettingsPermissionPolicy(options).snapshot(token));
    }
    void configuredDirectorySupportsReadWriteEditAndRevocation() {
        agent_ctest::Workspace base;const auto work=base.path()+"/work",extra=base.path()+"/shared";
        CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(extra));settings(work,{"../shared"});put(extra+"/before.txt","old value");
        a::PermissionSettingsOptions options;options.workingDirectory=work;
        auto policy=std::make_shared<a::SettingsPermissionPolicy>(options);
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);
        a::ToolRunner runner(registry,policy);a::ToolContext context{"session","run",work};
        auto result=runner.run({"r","Read",{{"path","../shared/before.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.text,std::string("old value"));
        result=runner.run({"e","Edit",{{"path","../shared/before.txt"},{"old_string","old"},{"new_string","new"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
        result=runner.run({"w","Write",{{"path",extra+"/created.txt"},{"content","created"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(extra+"/before.txt");CTEST_CHECK(agent_files::openRead(file,filePathForIO));CTEST_COMPARE(agent_files::read(file,file.size()),std::string("new value"));
        settings(work,{});
        CTEST_CHECK(runner.run({"r2","Read",{{"path",extra+"/before.txt"}}},context).isError);
        CTEST_CHECK(runner.run({"w2","Write",{{"path",extra+"/revoked.txt"},{"content","forbidden"}}},context).isError);
        CTEST_CHECK(!agent_ctest::exists(extra+"/revoked.txt"));
    }
    void explicitPathRulesAndShellRedirectsUseTheAddedRoot() {
        agent_ctest::Workspace base;const auto work=base.path()+"/work",extra=base.path()+"/shared";
        CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(extra));settings(work,{"../shared"});
        a::PermissionSettingsOptions options;options.workingDirectory=work;
        options.inlineSettings={{"permissions",ii::json::Object{{"allow",ii::json::Array{"Bash(printf:*)"}},
            {"deny",ii::json::Array{"Edit(/"+extra+"/blocked.txt)"}}}}};
        auto policy=std::make_shared<a::SettingsPermissionPolicy>(options);
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);
        a::ToolRunner runner(registry,policy);a::ToolContext context{"session","run",work};
        CTEST_CHECK(runner.run({"deny","Write",{{"path",extra+"/blocked.txt"},{"content","forbidden"}}},context).isError);
        CTEST_CHECK(!agent_ctest::exists(extra+"/blocked.txt"));
#if defined(__unix__) || defined(__APPLE__)
        auto result=runner.run({"bash","Bash",{{"command","printf value > ../shared/shell.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(extra+"/shell.txt");CTEST_CHECK(agent_files::openRead(file,filePathForIO));CTEST_COMPARE(agent_files::read(file,file.size()),std::string("value"));
        CTEST_CHECK(runner.run({"deny-shell","Bash",{{"command","printf value > ../shared/blocked.txt"}}},context).isError);
        CTEST_CHECK(!agent_ctest::exists(extra+"/blocked.txt"));
#endif
    }
    void searchCanSelectAnAddedDirectory() {
        agent_ctest::Workspace base;const auto work=base.path()+"/work",extra=base.path()+"/shared";
        CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(extra));settings(work,{"../shared"});put(extra+"/a.txt","MATCH");put(extra+"/b.bin","ignore");
        a::PermissionSettingsOptions options;options.workingDirectory=work;
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);
        a::ToolRunner runner(registry,std::make_shared<a::SettingsPermissionPolicy>(options));a::ToolContext context{"session","run",work};
        auto result=runner.run({"g","Glob",{{"path","../shared"},{"pattern","*.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.data["paths"].array(),ii::json::Array{"a.txt"});
        result=runner.run({"s","Grep",{{"path","../shared"},{"pattern","MATCH"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.data["matches"].array().size(),1);
        CTEST_CHECK(runner.run({"outside","Grep",{{"path",".."},{"pattern","MATCH"}}},context).isError);
    }
    void callerCannotInjectDirectoriesAndPrivatePathsRemainHidden() {
        agent_ctest::Workspace base;const auto work=base.path()+"/work",extra=base.path()+"/shared",secret=extra+"/private";
        settings(work,{"../shared"});put(secret+"/token.txt","SECRET");put(extra+"/public.txt","PUBLIC");
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work,{},std::vector<std::string>{secret});
        a::ToolContext context{"session","run",work};context.workingDirectories={base.path()};
        a::ToolRunner fixed(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        CTEST_CHECK(fixed.run({"injected","Read",{{"path",extra+"/public.txt"}}},context).isError);
        a::PermissionSettingsOptions options;options.workingDirectory=work;
        a::ToolRunner runner(registry,std::make_shared<a::SettingsPermissionPolicy>(options));
        CTEST_CHECK(runner.run({"private-read","Read",{{"path",secret+"/token.txt"}}},context).isError);
        CTEST_CHECK(runner.run({"private-write","Write",{{"path",secret+"/created.txt"},{"content","forbidden"}}},context).isError);
        const auto privateCase=extra+"/PRIVATE";
        if(agent_ctest::exists(privateCase)) {
            CTEST_CHECK(runner.run({"private-case-read","Read",{{"path",privateCase+"/TOKEN.TXT"}}},context).isError);
            CTEST_CHECK(runner.run({"private-case-write","Write",{{"path",privateCase+"/created.txt"},{"content","forbidden"}}},context).isError);
            CTEST_CHECK(!agent_ctest::exists(secret+"/created.txt"));
        }
        auto result=runner.run({"search","Grep",{{"path",extra},{"pattern","SECRET"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(result.data["matches"].array().empty());
        result=runner.run({"list","Glob",{{"path",extra},{"pattern","**"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.data["paths"].array(),ii::json::Array{"public.txt"});
        context.artifactsDirectory=secret+"/own";put(context.artifactsDirectory+"/output.txt","OWN");
        result=runner.run({"artifact","Read",{{"path",context.artifactsDirectory+"/output.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.text,std::string("OWN"));
        CTEST_CHECK(runner.run({"artifact-write","Write",{{"path",context.artifactsDirectory+"/other.txt"},{"content","forbidden"}}},context).isError);
    }
    void symlinkAuthorityStaysBoundUntilSettingsChange() {
#if !defined(__unix__) && !defined(__APPLE__)
        agent_ctest::skip("Requires POSIX symlink behavior");
#endif
        agent_ctest::Workspace base;const auto work=base.path()+"/work",first=base.path()+"/first",second=base.path()+"/second",link=base.path()+"/link";
        put(first+"/data.txt","FIRST");put(second+"/data.txt","SECOND");CTEST_CHECK(createNativeTestLink(first,link));settings(work,{"../link"});
        a::PermissionSettingsOptions options;options.workingDirectory=work;
        auto policy=std::make_shared<a::SettingsPermissionPolicy>(options);
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);
        a::ToolRunner runner(registry,policy);a::ToolContext context{"session","run",work};
        auto result=runner.run({"first","Read",{{"path",link+"/data.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.text,std::string("FIRST"));
        CTEST_CHECK(removeNativeTestLink(link));CTEST_CHECK(createNativeTestLink(second,link));
        CTEST_CHECK(runner.run({"changed","Read",{{"path",link+"/data.txt"}}},context).isError);
        result=runner.run({"bound","Read",{{"path",first+"/data.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.text,std::string("FIRST"));
        iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(work+"/.claude/settings.json");CTEST_CHECK(agent_ctest::openAppend(f,fPathForIO));CTEST_COMPARE(agent_files::write(f,"\n"),std::int64_t(1));f.close();
        result=runner.run({"new-source","Read",{{"path",link+"/data.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.text,std::string("SECOND"));
    }
    void duplicateCliGrantKeepsItsOriginalBindingAfterSettingsRemoval() {
#if !defined(__unix__) && !defined(__APPLE__)
        agent_ctest::skip("Requires POSIX symlink behavior");
#endif
        agent_ctest::Workspace base;const auto work=base.path()+"/work",first=base.path()+"/first",second=base.path()+"/second",link=base.path()+"/shared";
        put(first+"/data.txt","FIRST");put(second+"/data.txt","SECOND");CTEST_CHECK(createNativeTestLink(first,link));
        settings(work,{"../shared"});a::PermissionSettingsOptions options;options.workingDirectory=work;options.additionalDirectories={"../shared"};
        auto policy=std::make_shared<a::SettingsPermissionPolicy>(options);
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);
        a::ToolRunner runner(registry,policy);a::ToolContext context{"session","run",work};
        auto result=runner.run({"original","Read",{{"path","../shared/data.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.text,std::string("FIRST"));
        CTEST_CHECK(removeNativeTestLink(link));CTEST_CHECK(createNativeTestLink(second,link));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(work+"/.claude/settings.json");CTEST_CHECK(agent_ctest::openAppend(file,filePathForIO));CTEST_COMPARE(agent_files::write(file,"\n"),std::int64_t(1));file.close();
        result=runner.run({"changed-settings","Read",{{"path","../shared/data.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.text,std::string("SECOND"));
        result=runner.run({"still-cli-bound","Read",{{"path",first+"/data.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.text,std::string("FIRST"));
        settings(work,{});
        CTEST_CHECK(runner.run({"retargeted","Read",{{"path","../shared/data.txt"}}},context).isError);
        result=runner.run({"original-cli-target","Read",{{"path",first+"/data.txt"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.text,std::string("FIRST"));
        const auto snapshot=policy->snapshot();CTEST_COMPARE(snapshot.additionalDirectories.size(),1);
        CTEST_COMPARE(snapshot.additionalDirectories.front().object()["source"].text(),std::string("cliArg"));
        CTEST_COMPARE(snapshot.additionalDirectories.front().object()["status"].text(),std::string("target_changed"));
    }
    void preparedExternalTargetCannotBeReplacedBeforeExecution() {
#if !defined(__unix__) && !defined(__APPLE__)
        agent_ctest::skip("Requires POSIX symlink behavior");
#endif
        agent_ctest::Workspace base;const auto work=base.path()+"/work",extra=base.path()+"/shared",other=base.path()+"/other";
        CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(extra));CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(other));settings(work,{"../shared"});
        a::PermissionSettingsOptions options;options.workingDirectory=work;
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);
        a::ToolRunner runner(registry,std::make_shared<a::SettingsPermissionPolicy>(options));a::ToolContext context{"session","run",work};
        const auto result=runner.run({"write","Write",{{"path","../shared/target.txt"},{"content","forbidden"}}},context,[&](const a::Event& event) {
            if(event.kind==a::EventKind::ToolStarted) {
                if(!agent_ctest::moveFolder(extra,base.path()+"/original")||!createNativeTestLink(other,extra))throw std::runtime_error("replace fixture path");
            }
        });
        CTEST_CHECK(result.isError);CTEST_CHECK(!agent_ctest::exists(other+"/target.txt"));CTEST_CHECK(!agent_ctest::exists(base.path()+"/original/target.txt"));
    }
};
int main(int argc, char** argv)
{
    
    if (argc > 2) { std::cerr << "Expected a case name or --offline" << std::endl; return 1; }
    const std::string_view selection = argc == 2 ? argv[1] : "";
    const bool offline = selection == "--offline";
    agent_ctest::CTestRunner runner(offline ? std::string_view{} : selection);
    WorkingDirectoriesTests tests;
    runner.run("directorySourcesValidationAndLimits", [&] { tests.directorySourcesValidationAndLimits(); });
    runner.run("configuredDirectorySupportsReadWriteEditAndRevocation", [&] { tests.configuredDirectorySupportsReadWriteEditAndRevocation(); });
    if (!offline)
        runner.run("explicitPathRulesAndShellRedirectsUseTheAddedRoot", [&] { tests.explicitPathRulesAndShellRedirectsUseTheAddedRoot(); });
    if (!offline)
        runner.run("searchCanSelectAnAddedDirectory", [&] { tests.searchCanSelectAnAddedDirectory(); });
    if (!offline)
        runner.run("callerCannotInjectDirectoriesAndPrivatePathsRemainHidden", [&] { tests.callerCannotInjectDirectoriesAndPrivatePathsRemainHidden(); });
    runner.run("symlinkAuthorityStaysBoundUntilSettingsChange", [&] { tests.symlinkAuthorityStaysBoundUntilSettingsChange(); });
    runner.run("duplicateCliGrantKeepsItsOriginalBindingAfterSettingsRemoval", [&] { tests.duplicateCliGrantKeepsItsOriginalBindingAfterSettingsRemoval(); });
    runner.run("preparedExternalTargetCannotBeReplacedBeforeExecution", [&] { tests.preparedExternalTargetCannotBeReplacedBeforeExecution(); });
    return runner.result();
}
