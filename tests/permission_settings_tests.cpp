#include <algorithm>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <filesystem>
#include <AgentFiles.h>
#include "native_link.h"
#include "iiMultimodalAgent/agent/PermissionSettings.h"
#include "CTestSupport.h"
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
namespace {
void save(const std::string& path, const ii::json::Object& object) {
    if (!iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent())) throw std::runtime_error("fixture directory");
    iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path); if (!agent_files::openWrite(f,fPathForIO) || agent_files::write(f,ii::json::serialize(object)) < 0) throw std::runtime_error("fixture settings");
}
ii::json::Object permissions(const char* behavior, const std::vector<std::string>& rules) {
    return {{"permissions", ii::json::Object{{behavior, ii::json::string_array(rules)}}}};
}
a::ToolDefinition writeTool() { return {"Write", "write", {{"type", "object"}}}; }
}
class PermissionSettingsTests final {
public:
    void matchesIndependentNodeIgnoreCorpus() {
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(std::string(IIMULTIMODAL_PERMISSION_TEST_DATA_DIR)).join("permission_settings_patterns.json"));CTEST_CHECK(agent_files::openRead(file,filePathForIO));
        const auto data=ii::json::read_document(agent_files::read(file,file.size())).value_or(ii::json::Item{}).object();CTEST_CHECK(data["cases"].array().size()>=40);
        agent_ctest::Workspace root;a::ToolContext c;c.workingDirectory=root.path();
        a::ToolDefinition read{"Read","read",{{"type","object"}},{},true};
        for(const auto& value:data["cases"].array()) {
            const auto row=value.object();std::vector<std::string> rules;for(const auto& pattern:row["patterns"].array())rules.push_back("Read("+pattern.text()+")");
            a::PermissionSettingsOptions options;options.workingDirectory=root.path();options.inlineSettings=permissions("deny",rules);
            a::SettingsPermissionPolicy policy(options);
            const bool denied=policy.decide(read,{{"path",row["path"]}},c).behavior==a::PermissionBehavior::Deny;
            CTEST_CHECK_MESSAGE(denied==row["denied"].flag(),(ii::json::serialize(row)).c_str());
        }
    }
    void mergesSourcesAndRefreshesRemoval() {
        agent_ctest::Workspace root; const auto work = root.join("work"); CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work));
        a::PermissionSettingsOptions o; o.workingDirectory = work; o.userDirectory = root.join("user"); o.managedDirectory = root.join("managed");
        o.flagFiles = {root.join("flag.json")}; o.inlineSettings = permissions("ask", {"Bash(rm:*)"});
        save(o.userDirectory+"/settings.json", permissions("allow", {"Write(/user/**)"}));
        save(work+"/.claude/settings.json", permissions("allow", {"Write(/src/**)"}));
        save(work+"/.claude/settings.local.json", permissions("deny", {"Write(/src/private/**)"}));
        save(o.flagFiles[0], permissions("allow", {"Skill(review)"}));
        save(o.managedDirectory+"/managed-settings.json", {{"permissions", ii::json::Object{{"defaultMode", "dontAsk"}}}});
        a::SettingsPermissionPolicy policy(o); a::ToolContext c; c.workingDirectory = work;
        CTEST_COMPARE(policy.decide(writeTool(), {{"path", "src/code.cpp"}}, c).behavior, a::PermissionBehavior::Allow);
        CTEST_COMPARE(policy.decide(writeTool(), {{"path", "src/private/secret"}}, c).behavior, a::PermissionBehavior::Deny);
        auto snapshot = policy.snapshot(); CTEST_COMPARE(snapshot.mode, a::PermissionMode::DontAsk); CTEST_COMPARE(snapshot.sources.size(), 6);
        CTEST_CHECK(snapshot.toJson().contains("rules"));
        save(work+"/.claude/settings.local.json", {});
        CTEST_COMPARE(policy.decide(writeTool(), {{"path", "src/private/secret"}}, c).behavior, a::PermissionBehavior::Allow);
        save(work+"/.claude/settings.json", {});
        CTEST_COMPARE(policy.decide(writeTool(), {{"path", "src/code.cpp"}}, c).behavior, a::PermissionBehavior::Deny);
    }
    void managedDropInsAndSourceSelection() {
        agent_ctest::Workspace root; const auto work = root.join("work"); CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work));
        a::PermissionSettingsOptions o; o.workingDirectory=work; o.managedDirectory=root.join("managed"); o.enabledSources={};
        save(work+"/.claude/settings.json", permissions("deny", {"Write"}));
        save(o.managedDirectory+"/managed-settings.json", {{"allowManagedPermissionRulesOnly",true},{"permissions",ii::json::Object{{"defaultMode","dontAsk"}}}});
        save(o.managedDirectory+"/managed-settings.d/10-base.json", permissions("allow",{"Write(/managed/**)"}));
        save(o.managedDirectory+"/managed-settings.d/20-mode.json", {{"permissions",ii::json::Object{{"defaultMode","plan"}}}});
        save(o.managedDirectory+"/managed-settings.d/.hidden.json", permissions("deny",{"Write"}));
        a::SettingsPermissionPolicy policy(o, {{"Write",a::PermissionBehavior::Allow}});
        auto s=policy.snapshot(); CTEST_CHECK(s.managedRulesOnly); CTEST_COMPARE(s.mode,a::PermissionMode::Plan); CTEST_COMPARE(s.sources.size(),3);
        CTEST_COMPARE(s.rules.front().source,std::string("policySettings"));
        for(const auto& rule:s.rules)CTEST_CHECK(rule.source=="policySettings"||rule.source=="host.settingsProtection");
        o.modeOverride=a::PermissionMode::Default; a::SettingsPermissionPolicy normal(o,{{"Write",a::PermissionBehavior::Allow}});
        a::ToolContext c; c.workingDirectory=work;c.allowedTools={"Skill(review)"};
        CTEST_COMPARE(normal.decide(writeTool(),{{"path","elsewhere"}},c).behavior,a::PermissionBehavior::Ask);
        CTEST_COMPARE(normal.decide(writeTool(),{{"path","managed/file"}},c).behavior,a::PermissionBehavior::Allow);
    }
    void anchoredBasenamesNegationAndSourceRoots() {
        agent_ctest::Workspace root; const auto work=root.join("work"); CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work+"/sub"));
        a::PermissionSettingsOptions o; o.workingDirectory=work; o.homeDirectory=root.path();o.userDirectory=work+"/config";
        save(o.userDirectory+"/settings.json", permissions("allow",{"Write(/only/**)"}));
        save(work+"/.claude/settings.json",permissions("deny",{"Read(.env)","Read([Ss]ecret?.txt)","Read(/locked/*)","Read(!/locked/public.txt)"}));
        a::SettingsPermissionPolicy p(o);a::ToolContext c;c.workingDirectory=work;
        a::ToolDefinition read{"Read","read",{{"type","object"}},{},true};
        for(const auto& path:{".env","sub/.env","sub/Secret1.txt","locked/private.txt"})
            CTEST_COMPARE(p.decide(read,{{"path",path}},c).behavior,a::PermissionBehavior::Deny);
        CTEST_COMPARE(p.decide(read,{{"path","locked/public.txt"}},c).behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(p.decide(writeTool(),{{"path","config/only/file"}},c).behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(p.decide(writeTool(),{{"path","only/file"}},c).behavior,a::PermissionBehavior::Ask);
    }
    void disabledBypassAndInvalidSettingsDoNotGrant() {
        agent_ctest::Workspace root; a::PermissionSettingsOptions o;o.workingDirectory=root.path();o.modeOverride=a::PermissionMode::Bypass;
        save(root.join(".claude/settings.json"),{{"permissions",ii::json::Object{{"defaultMode","plan"},{"disableBypassPermissionsMode","disable"}}}});
        a::SettingsPermissionPolicy p(o);CTEST_COMPARE(p.snapshot().mode,a::PermissionMode::Plan);
        save(root.join(".claude/settings.json"),{{"permissions",ii::json::Object{{"deny",ii::json::Array{42}}}}});
        CTEST_THROWS(Error,p.snapshot());
        a::ToolContext c;c.workingDirectory=root.path();CTEST_THROWS(Error,p.decide(writeTool(),{{"path","file"}},c));
    }
    void unicodeDirectoryParentsAndDuplicateNegations() {
        agent_ctest::Workspace root;a::PermissionSettingsOptions o;o.workingDirectory=root.path();
        o.inlineSettings=permissions("deny",{"Read(비밀?.txt)","Read([가-힣]문서.txt)","Read(ÉTUDE.txt)","Read(/private/)","Read(!/private/visible.txt)",
            "Read(/flat/*)","Read(!/flat/public.txt)","Read(/flat/*)"});
        a::SettingsPermissionPolicy p(o);a::ToolContext c;c.workingDirectory=root.path();
        a::ToolDefinition read{"Read","read",{{"type","object"}},{},true};
        for(const auto& path:{"sub/비밀가.txt","한문서.txt","étude.txt","private/visible.txt","flat/secret"})
            CTEST_COMPARE(p.decide(read,{{"path",path}},c).behavior,a::PermissionBehavior::Deny);
        for(const auto& path:{"비밀가나.txt","public.txt","flat/public.txt"})
            CTEST_COMPARE(p.decide(read,{{"path",path}},c).behavior,a::PermissionBehavior::Allow);
    }
    void filesCannotSilentlyDropRulesOrRewriteAuthority() {
        agent_ctest::Workspace root;a::PermissionSettingsOptions o;o.workingDirectory=root.path();o.fallbackMode=a::PermissionMode::DontAsk;
        const auto path=root.join(".claude/settings.json");save(path,permissions("allow",{"Edit"}));
        a::SettingsPermissionPolicy p(o);a::ToolContext c;c.workingDirectory=root.path();
        CTEST_COMPARE(p.decide(writeTool(),{{"path","ordinary.txt"}},c).behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(p.decide(writeTool(),{{"path",".claude/./settings.json"}},c).behavior,a::PermissionBehavior::Deny);
        CTEST_COMPARE(p.decide(writeTool(),{{"path","nested/.claude/settings.local.json"}},c).behavior,a::PermissionBehavior::Deny);
        CTEST_CHECK(agent_ctest::remove(path));CTEST_CHECK(createNativeTestLink(root.join("missing.json"),path));CTEST_THROWS(Error,p.snapshot());
        CTEST_CHECK(agent_ctest::remove(path));CTEST_CHECK(iiFileProvider::fsio::createDirectoryExclusive(path));CTEST_THROWS(Error,p.snapshot());CTEST_CHECK(agent_ctest::removeEmpty(path));
        save(path,permissions("deny",{"Write"}));
#if defined(__unix__) || defined(__APPLE__)
        CTEST_CHECK(iiFileProvider::fsio::setMode(path,{}));CTEST_THROWS(Error,p.snapshot());CTEST_CHECK(iiFileProvider::fsio::setMode(path,std::filesystem::perms::owner_read|std::filesystem::perms::owner_write));
#endif
        o.maxFileBytes=16;a::SettingsPermissionPolicy tiny(o);CTEST_THROWS(Error,tiny.snapshot());
        o.maxFileBytes=1024;o.inlineSettings={{"permissions",ii::json::Object{{"unknownDirectories",ii::json::Array{root.join("outside")}}}}};
        a::SettingsPermissionPolicy unsupported(o);CTEST_CHECK(std::ranges::contains(unsupported.snapshot().unsupportedFeatures, "permissions.unknownDirectories"));
        CTEST_THROWS(Error,unsupported.decide(writeTool(),{{"path","file"}},c));
    }
    void finalComponentDirectoryMetadataIsRefreshedBeforeMatching() {
        agent_ctest::Workspace root;a::PermissionSettingsOptions o;o.workingDirectory=root.path();
        o.inlineSettings=permissions("deny",{"Read(target/)"});
        a::SettingsPermissionPolicy policy(o);a::ToolContext context;context.workingDirectory=root.path();
        a::ToolDefinition read{"Read","read",{{"type","object"}},{},true};
        const ii::json::Object input{{"path","target"}};
        CTEST_CHECK(iiFileProvider::fsio::createDirectoryExclusive(root.join("target")));
        CTEST_COMPARE(policy.decide(read,input,context).behavior,a::PermissionBehavior::Deny);
        CTEST_CHECK(agent_ctest::removeEmpty(root.join("target")));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(root.join("target"));CTEST_CHECK(agent_files::openWrite(file,filePathForIO));file.close();
        CTEST_COMPARE(policy.decide(read,input,context).behavior,a::PermissionBehavior::Allow);
        CTEST_CHECK(iiFileProvider::fsio::removeFile(iiFileProvider::fsio::text(filePathForIO)));
        CTEST_COMPARE(policy.decide(read,input,context).behavior,a::PermissionBehavior::Allow);
    }
    void hostilePatternsAreBoundedAndCancellationPropagates() {
        agent_ctest::Workspace root;a::PermissionSettingsOptions o;o.workingDirectory=root.path();
        o.inlineSettings=permissions("deny",{"Read("+agent_ctest::repeat(std::string("*a"),160)+"b)"});
        a::SettingsPermissionPolicy p(o);a::ToolContext c;c.workingDirectory=root.path();
        a::ToolDefinition read{"Read","read",{{"type","object"}},{},true};
        auto elapsed=std::chrono::steady_clock::now();elapsed=std::chrono::steady_clock::now();
        try { p.decide(read,{{"path",std::string(240,'a')+'b'}},c);agent_ctest::fail(__FILE__, __LINE__, "Pattern exhaustion must fail the decision"); }
        catch(const Error& error) { CTEST_COMPARE(error.code(),ErrorCode::ResourceLimit); }
        CTEST_CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-elapsed).count()<2000);
        c.cancellation.cancel();
        try { p.decide(read,{{"path","file"}},c);agent_ctest::fail(__FILE__, __LINE__, "Expected cancellation"); }
        catch(const Error& error) { CTEST_COMPARE(error.code(),ErrorCode::Cancelled); }
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    PermissionSettingsTests tests;
    runner.run("matchesIndependentNodeIgnoreCorpus", [&] { tests.matchesIndependentNodeIgnoreCorpus(); });
    runner.run("mergesSourcesAndRefreshesRemoval", [&] { tests.mergesSourcesAndRefreshesRemoval(); });
    runner.run("managedDropInsAndSourceSelection", [&] { tests.managedDropInsAndSourceSelection(); });
    runner.run("anchoredBasenamesNegationAndSourceRoots", [&] { tests.anchoredBasenamesNegationAndSourceRoots(); });
    runner.run("disabledBypassAndInvalidSettingsDoNotGrant", [&] { tests.disabledBypassAndInvalidSettingsDoNotGrant(); });
    runner.run("unicodeDirectoryParentsAndDuplicateNegations", [&] { tests.unicodeDirectoryParentsAndDuplicateNegations(); });
    runner.run("filesCannotSilentlyDropRulesOrRewriteAuthority", [&] { tests.filesCannotSilentlyDropRulesOrRewriteAuthority(); });
    runner.run("finalComponentDirectoryMetadataIsRefreshedBeforeMatching", [&] { tests.finalComponentDirectoryMetadataIsRefreshedBeforeMatching(); });
    runner.run("hostilePatternsAreBoundedAndCancellationPropagates", [&] { tests.hostilePatternsAreBoundedAndCancellationPropagates(); });
    return runner.result();
}
