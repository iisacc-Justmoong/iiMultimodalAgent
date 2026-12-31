#include <format>
#include <iostream>
#include "NativeFixture.h"
#include <PathInfo.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include "native_link.h"
#include "iiMultimodalAgent/agent/PermissionRules.h"
#include "iiMultimodalAgent/agent/Tools.h"
#include "CTestSupport.h"
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
class PermissionRulesTests final {
public:
    void initTestCase() {
#if defined(__unix__) || defined(__APPLE__)
        // Record the cold parser result separately from semantic assertions.
        // Paging/instrumentation can consume the production 100 ms budget;
        // one warm-up keeps later syntax tests from testing cold-start latency.
        a::ToolDefinition bash{"Bash","shell",{{"type","object"}}};a::ToolContext context;
        context.allowedTools={"Bash(printf:*)"};auto timer=std::chrono::steady_clock::now();timer=std::chrono::steady_clock::now();
        const auto decision=a::RulePolicy().decide(bash,{{"command","printf parser-warmup"}},context);
    std::clog<<std::format("cold_parser_behavior={} reason={} elapsed_ms={}",int(decision.behavior),decision.reason,std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-timer).count())<<std::endl;
        CTEST_CHECK(decision.behavior==a::PermissionBehavior::Allow||decision.behavior==a::PermissionBehavior::Ask);
#endif
    }
    void parsesListsWithoutSplittingArgumentPatterns() {
        CTEST_COMPARE(a::parsePermissionRules({"Read, Bash(git status:*)", "Write(src/**) Skill(review:*)"}),
            std::vector<std::string>({"Read","Bash(git status:*)","Write(src/**)","Skill(review:*)"}));
        CTEST_THROWS(Error,a::parsePermissionRules({"Bash(unclosed"}));
        CTEST_THROWS(Error,a::parsePermissionRules({"Bash(ok) trailing)"}));
    }
    void precedenceAndInvocationLifetime() {
        a::ToolDefinition tool{"Write","Write",{{"type","object"}}};a::ToolContext context;context.allowedTools={"Write"};
        CTEST_COMPARE(a::RulePolicy().decide(tool,{},context).behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(a::RulePolicy(a::PermissionMode::DontAsk).decide(tool,{},context).behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(a::RulePolicy(a::PermissionMode::Plan).decide(tool,{},context).behavior,a::PermissionBehavior::Deny);
        for(auto behavior:{a::PermissionBehavior::Ask,a::PermissionBehavior::Deny})
            CTEST_COMPARE(a::RulePolicy(a::PermissionMode::Bypass,{{"Write",behavior}}).decide(tool,{},context).behavior,behavior);
        CTEST_COMPARE(a::RulePolicy().decide(tool,{},{}).behavior,a::PermissionBehavior::Ask);
    }
    void fileAndSkillRulesKeepTheirScope() {
        agent_ctest::Workspace root;a::ToolContext context;context.workingDirectory=root.path();context.allowedTools={"Write(src/**)","Skill(review:*)","mcp__society"};
        a::RulePolicy policy;
        a::ToolDefinition write{"Write","write",{{"type","object"}}};
        CTEST_COMPARE(policy.decide(write,{{"path","src/file.txt"}},context).behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(policy.decide(write,{{"path","src/../private.txt"}},context).behavior,a::PermissionBehavior::Ask);
        CTEST_COMPARE(policy.decide(write,{{"path","elsewhere/file.txt"}},context).behavior,a::PermissionBehavior::Ask);
        a::ToolDefinition skill{"Skill","skill",{{"type","object"}}};
        CTEST_COMPARE(policy.decide(skill,{{"skill","/review-pr"}},context).behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(policy.decide(skill,{{"skill","deploy"}},context).behavior,a::PermissionBehavior::Ask);
        CTEST_COMPARE(policy.decide({"mcp__society__store","store",{{"type","object"}}},{},context).behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(policy.decide({"mcp__societyOther__store","store",{{"type","object"}}},{},context).behavior,a::PermissionBehavior::Ask);
    }
    void bashChecksEveryCommandAndFindsNestedDenials() {
#if !(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)
        agent_ctest::skip("Bash executor required");
#endif
        a::ToolDefinition bash{"Bash","shell",{{"type","object"}}};a::ToolContext context;
        context.allowedTools={"Bash(git status:*)","Bash(printf:*)"};a::RulePolicy policy;
        for(const auto& cmd:{"git status", "git status --short && printf done", "git status | printf done"}) {
            auto timer=std::chrono::steady_clock::now();timer=std::chrono::steady_clock::now();
            const auto decision=policy.decide(bash,{{"command",cmd}},context);
        CTEST_CHECK_MESSAGE(decision.behavior==a::PermissionBehavior::Allow,
            std::format("command={} behavior={} reason={} elapsed_ms={}",cmd,int(decision.behavior),decision.reason,
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-timer).count()).c_str());
        }
        for(const auto& cmd:{"git status && rm file", "git status $(rm file)", "git status; unknown", "git status > /tmp/out", "git status\nunknown"})
            CTEST_CHECK(policy.decide(bash,{{"command",cmd}},context).behavior!=a::PermissionBehavior::Allow);
        a::RulePolicy denied(a::PermissionMode::Bypass,{{"Bash(rm:*)",a::PermissionBehavior::Deny}});
        for(const auto& cmd:{"rm file", "printf x && rm file", "printf $(rm file)", "FOO=bar 'rm' file", "(rm file)"})
            CTEST_COMPARE(denied.decide(bash,{{"command",cmd}},context).behavior,a::PermissionBehavior::Deny);
        CTEST_COMPARE(a::RulePolicy(a::PermissionMode::Bypass,{{"Bash(printf [x])",a::PermissionBehavior::Deny}})
            .decide(bash,{{"command","printf [x]; printf done"}},context).behavior,a::PermissionBehavior::Deny);
    }
    void redirectsSymlinksAndUnanalysedShellDoNotExpandGrants() {
#if !(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)
        agent_ctest::skip("Requires the Bash executor and filesystem symlinks");
#endif
        agent_ctest::Workspace root,outside;iiFileProvider::fsio::ensureDirectory(root.join("src"));iiFileProvider::fsio::ensureDirectory(root.join("private"));
        a::ToolContext context;context.workingDirectory=root.path();context.allowedTools={"Write(src/**)","Bash(printf:*)"};
        CTEST_CHECK(createNativeTestLink(root.join("private"),root.join("src/link")));
        a::ToolDefinition write{"Write","write",{{"type","object"}}},bash{"Bash","shell",{{"type","object"}}};
        CTEST_COMPARE(a::RulePolicy().decide(write,{{"path","src/link/secret"}},context).behavior,a::PermissionBehavior::Ask);
        CTEST_COMPARE(a::RulePolicy(a::PermissionMode::Bypass,{{"Write(private/**)",a::PermissionBehavior::Deny}}).decide(write,{{"path","src/link/secret"}},context).behavior,a::PermissionBehavior::Deny);
        CTEST_COMPARE(a::RulePolicy().decide(bash,{{"command","printf value > src/output"}},context).behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(a::RulePolicy(a::PermissionMode::Bypass,{{"Write(private/**)",a::PermissionBehavior::Deny}}).decide(bash,{{"command","printf value > src/link/secret"}},context).behavior,a::PermissionBehavior::Deny);
        for(const auto& cmd:{"printf $(unknown)","printf $DYNAMIC", "env FOO=bar printf x", "printf x &", "printf x; cd private; printf y > other", "printf x > $OUT", "printf 'unterminated"})
            CTEST_CHECK(a::RulePolicy().decide(bash,{{"command",cmd}},context).behavior!=a::PermissionBehavior::Allow);
        for(const auto& cmd:{"eval 'rm file'","sh -c 'rm file'","timeout 1 rm file","env -i rm file","$TOOL file"})
            CTEST_COMPARE(a::RulePolicy(a::PermissionMode::Bypass,{{"Bash(rm:*)",a::PermissionBehavior::Deny}}).decide(bash,{{"command",cmd}},context).behavior,a::PermissionBehavior::Deny);
        context.cancellation.cancel();CTEST_THROWS(Error,a::RulePolicy().decide(bash,{{"command","printf x"}},context));
    }
    void argumentRulesDoNotGrantUnknownToolsAndListsAreBounded() {
        a::ToolContext context;context.allowedTools={"custom(argument)","Agent(reader:*)"};
        CTEST_COMPARE(a::RulePolicy().decide({"custom","custom",{{"type","object"}}},{},context).behavior,a::PermissionBehavior::Ask);
        CTEST_COMPARE(a::RulePolicy().decide({"Agent","agent",{{"type","object"}}},{{"subagent_type","reader-fast"}},context).behavior,a::PermissionBehavior::Allow);
        CTEST_THROWS(Error,a::parsePermissionRules({std::string(65537,'x')}));
        std::vector<std::string> excessive;for(int i=0;i<257;++i)excessive.push_back("tool"+std::to_string(i));
        CTEST_THROWS(Error,a::parsePermissionRules(excessive));
    }
    void whitespaceCommandNameDoesNotBecomeCommandAndArgument() {
#if !(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)
        agent_ctest::skip("Requires the Bash executor");
#endif
        a::ToolDefinition bash{"Bash","shell",{{"type","object"}}};a::ToolContext context;
        context.allowedTools={"Bash(git status:*)"};
        for(const auto& command:{"'git status'", "git\\ status --short", "\"git status\""})
            CTEST_CHECK(a::RulePolicy().decide(bash,{{"command",command}},context).behavior!=a::PermissionBehavior::Allow);
        CTEST_COMPARE(a::RulePolicy().decide(bash,{{"command","'git' 'status' --short"}},context).behavior,a::PermissionBehavior::Allow);
    }
    void readWriteRedirectChecksBothAccessRules() {
#if !(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)
        agent_ctest::skip("Requires the Bash executor");
#endif
        agent_ctest::Workspace root;CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(root.join("private")));
        a::ToolDefinition bash{"Bash","shell",{{"type","object"}}};a::ToolContext context;
        context.workingDirectory=root.path();context.allowedTools={"Bash(cat:*)"};
        for(const auto& rule:{"Read(private/**)","Write(private/**)"})
            for(auto behavior:{a::PermissionBehavior::Ask,a::PermissionBehavior::Deny})
                CTEST_COMPARE(a::RulePolicy(a::PermissionMode::Bypass,{{rule,behavior}})
                    .decide(bash,{{"command","cat <> private/secret"}},context).behavior,behavior);
    }
    void trailingArgumentDoesNotReplaceRedirectTarget() {
#if !(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)
        agent_ctest::skip("Requires the Bash executor");
#endif
        agent_ctest::Workspace root;CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(root.join("private")));
        a::ToolDefinition bash{"Bash","shell",{{"type","object"}}};a::ToolContext context;
        context.workingDirectory=root.path();context.allowedTools={"Bash(printf:*)"};
        for(const auto& command:{"printf value > private/secret extra", "printf > private/secret -- other"})
            CTEST_COMPARE(a::RulePolicy(a::PermissionMode::Bypass,{{"Write(private/**)",a::PermissionBehavior::Deny}})
                .decide(bash,{{"command",command}},context).behavior,a::PermissionBehavior::Deny);
    }
    void filePermissionSnapshotRejectsPathReplacementBeforeExecution() {
#if !(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)
        agent_ctest::skip("Requires filesystem symlinks");
#endif
        for(bool ask:{false,true}) {
            agent_ctest::Workspace root;const auto workspace=iiFileProvider::fsio::PathInfo(root.path()).canonical();
            CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(workspace+"/src"));CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(workspace+"/private"));
            auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,workspace);
            auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Default,std::vector<a::PermissionRule>{
                {"Write(src/**)",ask?a::PermissionBehavior::Ask:a::PermissionBehavior::Allow},{"Write(private/**)",a::PermissionBehavior::Deny}});
            auto replace=[&]{if(!agent_ctest::moveFolder(workspace+"/src",workspace+"/original-src")||!createNativeTestLink(workspace+"/private",workspace+"/src"))throw std::runtime_error("replace test path");};
            a::ToolRunnerOptions options;if(ask)options.permission=[&](const auto&,const auto&,const auto&){replace();return true;};
            a::ToolRunner runner(registry,policy,options);a::ToolContext context{"session","run",workspace};
            const auto result=runner.run({"write","Write",{{"path","src/output"},{"content","FORBIDDEN"}}},context,[&](const a::Event& e){if(!ask&&e.kind==a::EventKind::ToolStarted)replace();});
            CTEST_CHECK(result.isError);CTEST_CHECK(!agent_ctest::exists(workspace+"/private/output"));
        }
    }
};
int main(int argc, char** argv)
{
    
    if (argc > 2) { std::cerr << "Expected a case name" << std::endl; return 1; }
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    PermissionRulesTests tests;
    try { tests.initTestCase(); }
    catch (const std::exception& error) { std::cerr << "initTestCase: " << error.what() << "\n"; return 1; }
    runner.run("parsesListsWithoutSplittingArgumentPatterns", [&] { tests.parsesListsWithoutSplittingArgumentPatterns(); });
    runner.run("precedenceAndInvocationLifetime", [&] { tests.precedenceAndInvocationLifetime(); });
    runner.run("fileAndSkillRulesKeepTheirScope", [&] { tests.fileAndSkillRulesKeepTheirScope(); });
    runner.run("bashChecksEveryCommandAndFindsNestedDenials", [&] { tests.bashChecksEveryCommandAndFindsNestedDenials(); });
    runner.run("redirectsSymlinksAndUnanalysedShellDoNotExpandGrants", [&] { tests.redirectsSymlinksAndUnanalysedShellDoNotExpandGrants(); });
    runner.run("argumentRulesDoNotGrantUnknownToolsAndListsAreBounded", [&] { tests.argumentRulesDoNotGrantUnknownToolsAndListsAreBounded(); });
    runner.run("whitespaceCommandNameDoesNotBecomeCommandAndArgument", [&] { tests.whitespaceCommandNameDoesNotBecomeCommandAndArgument(); });
    runner.run("readWriteRedirectChecksBothAccessRules", [&] { tests.readWriteRedirectChecksBothAccessRules(); });
    runner.run("trailingArgumentDoesNotReplaceRedirectTarget", [&] { tests.trailingArgumentDoesNotReplaceRedirectTarget(); });
    runner.run("filePermissionSnapshotRejectsPathReplacementBeforeExecution", [&] { tests.filePermissionSnapshotRejectsPathReplacementBeforeExecution(); });
    return runner.result();
}
