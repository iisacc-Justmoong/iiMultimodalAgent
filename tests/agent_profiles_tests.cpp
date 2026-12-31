#include <algorithm>
#include "NativeFixture.h"
#include <format>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <filesystem>
#include <AgentFiles.h>
#include "native_link.h"
#include "iiMultimodalAgent/agent/AgentProfiles.h"
#include "iiMultimodalAgent/agent/Subagents.h"
#include "../tools/AgentProfileConfig.h"
#include "CTestSupport.h"
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void put(const std::string& path,const std::string& bytes) {
    if(!iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent()))throw std::runtime_error("mkdir failed");
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(file,filePathForIO)||agent_files::write(file,bytes)!=bytes.size())throw std::runtime_error("write failed");
}
std::string profile(const std::string& description,const std::string& extra={}) {
    return "---\nname: reviewer\ndescription: "+description+"\n"+extra+"---\nInspect the requested file and report observed findings.\n";
}
}
class AgentProfileTests final {
public:
    void hostConfigValidationAndCatalogPrivacy() {
        agent_ctest::Workspace root;const auto path=root.join("host.json");
        put(path,"{\"directories\":[\"profiles\"],\"include_builtins\":false,\"model_aliases\":{\"small\":\"local\"},\"allowed_models\":[\"other\"]}");
        CTEST_CHECK(iiFileProvider::fsio::setMode(path,std::filesystem::perms::owner_read|std::filesystem::perms::owner_write));
        const auto configured=iiLocalLLMClient::profileConfig(path,false);
        CTEST_COMPARE(configured.profiles.directories,std::vector<std::string>{root.join("profiles")});CTEST_CHECK(!configured.profiles.includeBuiltins);
        CTEST_COMPARE(configured.modelAliases.at("small"),"local");CTEST_COMPARE(configured.allowedModels,std::vector<std::string>{"other"});
        CTEST_THROWS(Error,iiLocalLLMClient::profileConfig(path,true));
        for(const auto& invalid:{"{\"unknown\":true}","{\"overrides\":[]}","{\"model_aliases\":{\"small\":false}}","{\"include_project\":1}","{\"directories\":[\"https://invalid/\"]}"}) {
            put(path,invalid);CTEST_THROWS(Error,iiLocalLLMClient::profileConfig(path,false));
        }
        a::AgentProfileOptions options;options.projectBoundary=root.path();
        put(root.join(".claude/agents/read.md"),profile("unsupported","mcpServers:\n  remote:\n    env:\n      SECRET: PRIVATE_MARKER\n"));
        const auto catalog=a::discoverAgentProfiles(root.path(),options);CTEST_CHECK(std::ranges::contains(catalog.find("reviewer").unsupportedFeatures, "mcpServers"));
        CTEST_CHECK(!ii::json::serialize(catalog.toJson()).contains("PRIVATE_MARKER"));
        options.managedDirectory=root.join("managed");put(options.managedDirectory+"/read.md",profile("managed"));
        options.overrides={{"reviewer",false}};CTEST_COMPARE(a::discoverAgentProfiles(root.path(),options).find("reviewer").source,"managed");
    }
    void missingPreloadLeavesNoChildAndProfileBackgroundIsHonored() {
        std::string stage = "setup";
        try {
        agent_ctest::Workspace root;const auto workspace=root.join("workspace");iiFileProvider::fsio::ensureDirectory(workspace);
        class Model final:public a::Model { a::ModelReply generate(const a::ModelRequest&,const CancellationToken&,const TextCallback&) override{return {"done",{}};} };
        auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("parents");eo.projectContext.enabled=false;eo.compaction.automatic=false;
        a::SubagentOptions so;so.workingDirectory=workspace;so.stateDirectory=root.join("children");so.profiles.enabled=true;so.profiles.projectBoundary=workspace;
        auto agents=std::make_shared<a::Subagents>(model,registry,policy,eo,so);a::Subagents::attach(eo,agents);a::Engine engine(model,registry,policy,eo);const auto p=engine.createSession("local",workspace);
        const auto path=workspace+"/.claude/agents/review.md";put(path,profile("missing","skills: [missing]\n"));
        CTEST_CHECK(engine.runSubagentTool(p.id,"Agent",{{"prompt","go"},{"subagent_type","reviewer"}}).isError);
        CTEST_CHECK(agents->list(p.id).empty());CTEST_CHECK(a::SessionStore(so.stateDirectory+"/sessions").list().empty());
        put(path,profile("background","background: true\n"));
        std::string id;
        // Inspect every accepted background job while its worker starts. The
        // owner must remain visible throughout queued/running/completed changes.
        for (int attempt = 0; attempt < 32; ++attempt) {
            stage = std::format("launch background profile {}",attempt);
            const auto result=engine.runSubagentTool(p.id,"Agent",{{"prompt","go"},{"subagent_type","reviewer"},{"run_in_background",false}});
            CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.data["status"],"async_launched");
            stage = std::format("wait for background profile {}",attempt);
            id=result.data["agentId"].text();
            const auto output=agents->output(p.id,id,true,2000);
            CTEST_CHECK_MESSAGE(output["status"]=="completed",
                (std::format("background profile state: {}",output["status"].text())).c_str());
            CTEST_CHECK(output["finished"].flag());
            CTEST_COMPARE(output["owner_session_id"],p.id);
        }
        CTEST_COMPARE(agents->list(p.id).size(),32);
        // A fatal catalog error cannot prevent lifecycle cleanup or inspection.
        CTEST_CHECK(agent_ctest::remove(path));CTEST_CHECK(agent_files::removeOwned(workspace+"/.claude/agents"));
        CTEST_CHECK(createNativeTestLink(root.path(),workspace+"/.claude/agents"));
        stage = "stop with invalid profile catalog";
        engine.stopSubagents(p.id);
        stage = "inspect with invalid profile catalog";
        CTEST_CHECK(!engine.runSubagentTool(p.id,"AgentOutput",{{"agent_id",id}}).isError);
        } catch (const std::exception &error) { agent_ctest::fail(__FILE__, __LINE__, (stage + ": " + std::string(error.what())).c_str()); }
    }
    void actualExecutionFreezesPromptAndIntersectsCurrentScope() {
        agent_ctest::Workspace root;const auto workspace=root.join("workspace");iiFileProvider::fsio::ensureDirectory(workspace);
        class Model final:public a::Model {
        public:std::function<a::ModelReply(const a::ModelRequest&)> next;
            a::ModelReply generate(const a::ModelRequest& r,const CancellationToken&,const TextCallback&) override{return next(r);}
        };
        auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();
        registry->add({{"Read","read",{{"type","object"}}, {},true},[](const auto&,const auto&){return a::ToolResult{"observed"};}});
        registry->add({{"Write","write",{{"type","object"}}},[](const auto&,const auto&){throw std::runtime_error("write escaped");return a::ToolResult{};}});
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("parents");eo.projectContext.enabled=false;eo.compaction.automatic=false;
        a::SubagentOptions so;so.workingDirectory=workspace;so.stateDirectory=root.join("children");so.profiles.enabled=true;so.profiles.projectBoundary=workspace;
        const auto path=workspace+"/.claude/agents/review.md";
        put(path,profile("original","tools: Read\ninitialPrompt: INITIAL_ONLY_ONCE\n"));
        auto agents=std::make_shared<a::Subagents>(model,registry,policy,eo,so);a::Subagents::attach(eo,agents);
        a::Engine engine(model,registry,policy,eo);const auto parent=engine.createSession("local",workspace);
        model->next=[](const auto& r){
            if(!r.systemPrompt.contains("Inspect the requested file"))throw std::runtime_error("missing profile prompt");
            if(!r.messages.back().text.contains("INITIAL_ONLY_ONCE"))throw std::runtime_error("missing initial prompt");
            for(const auto& t:r.tools)if(t.name!="Read")throw std::runtime_error("scope leak");
            return a::ModelReply{"first",{}};
        };
        auto result=engine.runSubagentTool(parent.id,"Agent",{{"prompt","review"},{"subagent_type","reviewer"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
        const auto id=result.data["agentId"].text();const auto original=agents->output(parent.id,id)["profile"].object();CTEST_CHECK(!original["sha256"].text().empty());
        put(path,"---\nname: reviewer\ndescription: Changed\ntools: Write\n---\nREPLACED_PROMPT\n");
        CTEST_COMPARE(agents->profiles().find("reviewer").description,"Changed");
        model->next=[](const auto& r){
            if(r.systemPrompt.contains("REPLACED_PROMPT")||!r.tools.empty()||r.messages.back().text!="continue")throw std::runtime_error("resume changed frozen contract");
            return a::ModelReply{"resumed",{}};
        };
        result=engine.runSubagentTool(parent.id,"Agent",{{"prompt","continue"},{"resume",id}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
        CTEST_COMPARE(agents->output(parent.id,id)["profile"].object(),original);
        put(path,profile("Unsupported","isolation: worktree\n"));
        const auto denied=engine.runSubagentTool(parent.id,"Agent",{{"prompt","run"},{"subagent_type","reviewer"}});CTEST_CHECK(denied.isError);CTEST_COMPARE(agents->list(parent.id).size(),1);
    }
    void liveModelCatalogPreloadAndModelAuthorization() {
        agent_ctest::Workspace root;const auto workspace=root.join("workspace");iiFileProvider::fsio::ensureDirectory(workspace);
        class Model final:public a::Model { public:std::function<a::ModelReply(const a::ModelRequest&)> next;
            a::ModelReply generate(const a::ModelRequest& r,const CancellationToken&,const TextCallback&) override{return next(r);} };
        auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("parents");eo.projectContext.enabled=false;eo.compaction.automatic=false;
        a::SubagentOptions so;so.workingDirectory=workspace;so.stateDirectory=root.join("children");so.profiles.enabled=true;so.profiles.projectBoundary=workspace;so.modelAliases={{"small","authorized-local"}};
        auto agents=std::make_shared<a::Subagents>(model,registry,policy,eo,so);a::Subagents::attach(eo,agents);
        a::Engine engine(model,registry,policy,eo);const auto parent=engine.createSession("local",workspace);
        // Created after engine construction: the next turn and API must see it.
        put(workspace+"/.claude/agents/review.md",profile("Live agent","model: small\nskills: [inspect]\ntools: []\n"));
        put(workspace+"/.claude/skills/inspect/SKILL.md","---\nname: inspect\ndescription: Inspect data\n---\nPRELOADED_EVIDENCE ${CLAUDE_SESSION_ID}\n");
        int children=0;model->next=[&](const auto& r){
            if(r.contextId==parent.id){
                if(r.messages.back().role==a::MessageRole::Tool)return a::ModelReply{r.messages.back().data["result"].object()["text"].text(),{}};
                bool found=false;for(const auto& t:r.tools)if(t.name=="Agent")found=t.description.contains("Live agent")&&std::ranges::contains(t.inputSchema["properties"].object()["subagent_type"].object()["enum"].array(), "reviewer");
                if(!found)throw std::runtime_error("stale profile catalog");
                return a::ModelReply{{},{{"delegate","Agent",{{"prompt","review"},{"subagent_type","reviewer"}}}}};
            }
            ++children;if(r.model!="authorized-local"||!r.tools.empty())throw std::runtime_error("model or tool scope mismatch");
            bool found=false;for(const auto& m:r.messages)if(m.metadata.contains("iilocal.skill"))found|=m.text.contains("PRELOADED_EVIDENCE "+r.contextId);
            if(!found)throw std::runtime_error("profile skill missing");return a::ModelReply{"preloaded",{}};
        };
        const auto result=engine.run({parent.id,"delegate"}).result.get();CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_COMPARE(result.text,"preloaded");CTEST_COMPARE(children,1);
        put(workspace+"/.claude/agents/review.md",profile("Unauthorized model","model: arbitrary-model\n"));
        CTEST_CHECK(engine.runSubagentTool(parent.id,"Agent",{{"prompt","run"},{"subagent_type","reviewer"}}).isError);CTEST_COMPARE(agents->list(parent.id).size(),1);
        const auto catalog=engine.runSubagentTool(parent.id,"AgentProfiles");CTEST_CHECK(!catalog.isError);CTEST_CHECK(!catalog.data["profiles"].array().empty());
    }
    void precedenceAndLiveFileUpdates() {
        agent_ctest::Workspace root;const auto workspace=root.join("workspace");iiFileProvider::fsio::ensureDirectory(workspace);
        a::AgentProfileOptions options;options.projectBoundary=workspace;
        options.userDirectory=root.join("user");options.managedDirectory=root.join("managed");
        options.pluginDirectories={root.join("plugin")};options.directories={root.join("flags")};
        const std::vector<std::string> paths{options.pluginDirectories[0],options.userDirectory,workspace+"/.claude/agents",options.directories[0],options.managedDirectory};
        for(std::ptrdiff_t i=0;i<paths.size();++i)put(paths[i]+"/review.md",profile(std::to_string(i)));
        auto catalog=a::discoverAgentProfiles(workspace,options);CTEST_COMPARE(catalog.find("reviewer").description,"4");
        CTEST_COMPARE(catalog.find("reviewer").source,"managed");CTEST_CHECK(!catalog.find("reviewer").sha256.empty());
        CTEST_CHECK(catalog.shadowed.size()>=4);
        CTEST_CHECK(agent_ctest::remove(paths.back()+"/review.md"));
        catalog=a::discoverAgentProfiles(workspace,options);CTEST_COMPARE(catalog.find("reviewer").description,"3");
        put(paths[3]+"/review.md",profile("changed","tools: [Read, Glob]\ndisallowedTools: [Glob]\n"));
        catalog=a::discoverAgentProfiles(workspace,options);CTEST_COMPARE(catalog.find("reviewer").description,"changed");
        CTEST_COMPARE(catalog.find("reviewer").tools,std::vector<std::string>({"Read","Glob"}));
        CTEST_COMPARE(catalog.find("reviewer").disallowedTools,std::vector<std::string>({"Glob"}));
        for(const auto& item:catalog.toJson()["profiles"].array())CTEST_CHECK(!item.object().contains("system_prompt"));
    }
    void metadataValidationAndUnsupportedExecutionAreVisible() {
        agent_ctest::Workspace root;a::AgentProfileOptions options;options.projectBoundary=root.path();
        put(root.join(".claude/agents/read.md"),profile("Read specialist","tools: Read, Grep\nmodel: inherit\nmaxTurns: 3\nbackground: true\npermissionMode: plan\nskills: [inspect]\ninitialPrompt: Verify evidence first.\n"));
        auto catalog=a::discoverAgentProfiles(root.path(),options);auto p=catalog.find("reviewer");
        CTEST_COMPARE(p.tools,std::vector<std::string>({"Read","Grep"}));CTEST_CHECK(p.model.empty());CTEST_COMPARE(p.maxTurns,3);
        CTEST_CHECK(p.background);CTEST_COMPARE(p.permissionMode,"plan");CTEST_COMPARE(p.skills,std::vector<std::string>{"inspect"});CTEST_COMPARE(p.initialPrompt,"Verify evidence first.");
        put(root.join(".claude/agents/read.md"),profile("Unsupported isolation","isolation: worktree\n"));
        p=a::discoverAgentProfiles(root.path(),options).find("reviewer");CTEST_CHECK(std::ranges::contains(p.unsupportedFeatures, "isolation"));
        put(root.join(".claude/agents/read.md"),profile("bad","maxTurns: 0\n"));
        catalog=a::discoverAgentProfiles(root.path(),options);CTEST_CHECK(!catalog.failedFiles.empty());
        CTEST_THROWS(Error,catalog.find("reviewer"));
    }
    void projectHierarchyAndHostOverrides() {
        agent_ctest::Workspace root;const auto workspace=root.join("repo/child");iiFileProvider::fsio::ensureDirectory(workspace);
        a::AgentProfileOptions options;options.projectBoundary=root.join("repo");
        put(root.join("repo/.claude/agents/p.md"),profile("ancestor"));
        put(workspace+"/.claude/agents/p.md",profile("nearest"));
        CTEST_COMPARE(a::discoverAgentProfiles(workspace,options).find("reviewer").description,"nearest");
        a::SubagentDefinition host;host.name="reviewer";host.description="host";
        CTEST_COMPARE(a::discoverAgentProfiles(workspace,options,{host}).find("reviewer").description,"host");
        options.overrides={{"reviewer",ii::json::Object{{"description","json"},{"prompt","JSON system"},{"tools",ii::json::Array{}},{"maxTurns",2}}}};
        const auto p=a::discoverAgentProfiles(workspace,options,{host}).find("reviewer");CTEST_COMPARE(p.description,"json");CTEST_CHECK(p.tools.empty());CTEST_COMPARE(p.systemPrompt,"JSON system");
    }
    void scanConfinementCancellationAndFileLimits() {
        agent_ctest::Workspace root;const auto workspace=root.join("workspace");iiFileProvider::fsio::ensureDirectory(workspace+"/.claude/agents");
        a::AgentProfileOptions options;options.projectBoundary=workspace;
        put(root.join("outside.md"),profile("external"));CTEST_CHECK(createNativeTestLink(root.join("outside.md"),workspace+"/.claude/agents/link.md"));
        auto catalog=a::discoverAgentProfiles(workspace,options);CTEST_CHECK(!catalog.failedFiles.empty());
        CTEST_THROWS(Error,catalog.find("reviewer"));
        CancellationToken cancelled;cancelled.cancel();CTEST_THROWS(Error,a::discoverAgentProfiles(workspace,options,{},cancelled));
        CTEST_CHECK(agent_ctest::remove(workspace+"/.claude/agents/link.md"));put(workspace+"/.claude/agents/a.md",profile("valid"));
        options.maxTotalBytes=16;CTEST_THROWS(Error,a::discoverAgentProfiles(workspace,options));
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    AgentProfileTests tests;
    runner.run("hostConfigValidationAndCatalogPrivacy", [&] { tests.hostConfigValidationAndCatalogPrivacy(); });
    runner.run("missingPreloadLeavesNoChildAndProfileBackgroundIsHonored", [&] { tests.missingPreloadLeavesNoChildAndProfileBackgroundIsHonored(); });
    runner.run("actualExecutionFreezesPromptAndIntersectsCurrentScope", [&] { tests.actualExecutionFreezesPromptAndIntersectsCurrentScope(); });
    runner.run("liveModelCatalogPreloadAndModelAuthorization", [&] { tests.liveModelCatalogPreloadAndModelAuthorization(); });
    runner.run("precedenceAndLiveFileUpdates", [&] { tests.precedenceAndLiveFileUpdates(); });
    runner.run("metadataValidationAndUnsupportedExecutionAreVisible", [&] { tests.metadataValidationAndUnsupportedExecutionAreVisible(); });
    runner.run("projectHierarchyAndHostOverrides", [&] { tests.projectHierarchyAndHostOverrides(); });
    runner.run("scanConfinementCancellationAndFileLimits", [&] { tests.scanConfinementCancellationAndFileLimits(); });
    return runner.result();
}
