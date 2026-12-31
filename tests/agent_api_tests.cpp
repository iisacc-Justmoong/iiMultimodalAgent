#include <format>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <cstdint>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/ShellTasks.h>
#include <iiMultimodalAgent/agent/PermissionSettings.h>
#include <iiMultimodalAgent/agent/GraphQL.h>
#include <iiFileProviderPresentation.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <chrono>
#include <filesystem>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
using namespace std::chrono_literals;
namespace a = iiMultimodalAgent::agent;
namespace {
struct PresentationCleanup {
    std::filesystem::path root;
    ~PresentationCleanup(){try{iiFileProvider::native::Presentation::cancelPending(root);}catch(...){}}
};
const std::string firstToken(48, 'a'), secondToken(48, 'b');
class Model final : public a::Model {
public:
    std::atomic_bool waiting = false, cancelled = false;
    bool budgets = false, waitForSummary = false;
    std::optional<ContextBudget> measure(const a::ModelRequest& request, const CancellationToken& token) override {
        token.throwIfCancelled(); if (!budgets) return std::nullopt;
        std::int64_t count = 100 + request.systemPrompt.size() + request.tools.size() * 40;
        for (const auto& m : request.messages) count += m.text.size() + 10;
        return ContextBudget{count, 16384};
    }
    a::ModelReply generate(const a::ModelRequest& request, const CancellationToken& token, const TextCallback& delta) override {
        if (request.messages.back().text == "wait" || (request.summarizing && waitForSummary)) {
            waiting = true;
            while (!token.isCancelled()) std::this_thread::sleep_for(1ms);
            cancelled = true; token.throwIfCancelled();
        }
        if (request.summarizing) return {"API summary preserves the earlier request and observed response.", {}, {100, 12, 0, 0}};
        std::vector<std::string> values;
        for (const auto& m : request.messages) if (m.role == a::MessageRole::User) values.push_back(m.text);
        const auto text = ii::core::join_fields(values, '|'); if (delta) delta(text);
        return {text, {}, {1, 1, 0, 0}};
    }
};
a::ApiOptions options(agent_ctest::Workspace& root) {
    a::ApiOptions o{.engine={.decision={.enabled=false}}}; o.workingDirectory = root.join("workspace"); iiFileProvider::fsio::ensureDirectory(o.workingDirectory);
    o.stateDirectory = root.join("private"); o.clientTokens = {{"society", firstToken}, {"dreamscapes", secondToken}};
    return o;
}
ii::json::Object call(a::Api& api, std::string method, ii::json::Object p = {}, std::string token = firstToken) {
    auto request = api.dispatch(method, p, token);
    if (request.result.wait_for(3s) != std::future_status::ready) throw std::runtime_error("API request did not finish");
    return request.result.get().object();
}
template<class F> void error(F fn, ErrorCode expected) {
    try { fn(); agent_ctest::fail(__FILE__, __LINE__, "Expected API error"); }
    catch (const Error& e) { CTEST_COMPARE(e.code(), expected); }
}
}
class AgentApiTests {
public:
    void builtinIsoSkillIsAvailableThroughAuthenticatedApi() {
        agent_ctest::Workspace root; auto config = options(root); config.engine.webFetchEnabled = true;
        a::Api api(std::make_shared<Model>(), std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), config);
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        const auto items = call(api, "agent.skills.list", {{"session_id", id}})["skills"].array();
        CTEST_COMPARE(items.size(), 1); CTEST_COMPARE(items[0].object()["name"], "find-iso");
        CTEST_CHECK(!items[0].object().contains("content"));
        error([&] { call(api, "agent.skills.list", {{"session_id", id}}, secondToken); }, ErrorCode::NotFound);
        const auto run = call(api, "agent.run", {{"session_id", id}, {"skill", "find-iso"}, {"skill_arguments", "Debian arm64"}});
        CTEST_COMPARE(run["status"], "completed"); CTEST_CHECK(run["text"].text().contains("Debian arm64"));
    }
    void graphqlDirectApiUsesOwnedSessionsAndPermission() {
        agent_ctest::Workspace root;PresentationCleanup cleanup{iiFileProvider::fsio::path(root.path())};
        auto config=options(root);auto registry=std::make_shared<a::ToolRegistry>();
        a::GraphQLOptions graph;graph.endpoints["test"]={"https://example.com/graphql",{}};
        int calls=0;registry->add(a::graphQLTool(graph,[&](const auto&,const auto& input,const auto&,int,int){
            ++calls;return ii::json::Object{{"data",ii::json::Object{{"query",input["query"]}}}};
        }));
        a::Api api(std::make_shared<Model>(),registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),config);
        auto requestApi=[&](const std::string& method,const ii::json::Object& args,const std::string& token=firstToken) {
            auto job=api.dispatch(method,args,token);
            if(job.result.wait_for(30s)!=std::future_status::ready)throw std::runtime_error("GraphQL API test timed out");
            return job.result.get().object();
        };
        const auto session=requestApi("agent.sessions.create",{{"model","fixture"}})["session_id"].text();
        const ii::json::Object request{{"session_id",session},{"endpoint","test"},{"query","query { ping }"}};
        const auto result=requestApi("agent.graphql.execute",request);
        CTEST_CHECK(!result["is_error"].flag());CTEST_COMPARE(result["result"].object()["data"].object()["query"],"query { ping }");
        CTEST_CHECK(requestApi("agent.info",{})["graphql_enabled"].flag());CTEST_COMPARE(calls,1);
        error([&]{requestApi("agent.graphql.execute",request,secondToken);},ErrorCode::NotFound);
        CTEST_COMPARE(calls,1);
        agent_ctest::Workspace deniedRoot;PresentationCleanup deniedCleanup{iiFileProvider::fsio::path(deniedRoot.path())};auto deniedConfig=options(deniedRoot);
        a::Api deniedApi(std::make_shared<Model>(),registry,std::make_shared<a::RulePolicy>(),deniedConfig);
        auto create=deniedApi.dispatch("agent.sessions.create",{{"model","fixture"}},firstToken);
        CTEST_CHECK(create.result.wait_for(30s)==std::future_status::ready);
        const auto deniedSession=create.result.get().object()["session_id"].text();CTEST_CHECK(!deniedSession.empty());
        auto denied=deniedApi.dispatch("agent.graphql.execute",{{"session_id",deniedSession},{"endpoint","test"},{"query","query { ping }"}},firstToken);
        CTEST_CHECK(denied.result.wait_for(30s)==std::future_status::ready);CTEST_CHECK(denied.result.get().object()["is_error"].flag());
        CTEST_COMPARE(calls,1);
    }
    void teamRoutesUseAuthenticatedSessionIdentity(){
        agent_ctest::Workspace root;auto config=options(root);config.teamsEnabled=true;config.subagentsEnabled=true;config.engine.toolSearch.enabled=false;
        a::Api api(std::make_shared<Model>(),std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),config);
        const auto id=call(api,"agent.sessions.create",{{"model","local"}})["session_id"].text();
        const auto other=call(api,"agent.sessions.create",{{"model","local"}},secondToken)["session_id"].text();
        CTEST_CHECK(call(api,"agent.info")["teams_enabled"].flag());
        CTEST_COMPARE(call(api,"agent.info")["team_auto_task_claim_enabled"].flag(),config.engine.taskToolsEnabled);
        CTEST_CHECK(!call(api,"agent.teams.create",{{"session_id",id},{"team_name","society"}})["is_error"].flag());
        error([&]{call(api,"agent.teams.status",{{"session_id",id}},secondToken);},ErrorCode::NotFound);
        CTEST_CHECK(call(api,"agent.teams.status",{{"session_id",other}},secondToken)["result"].object()["team"].null());
        error([&]{call(api,"agent.teams.spawn",{{"session_id",id},{"prompt","Do not start an ordinary subagent"},{"description","Missing teammate name"}});},ErrorCode::InvalidArgument);
        const auto child=call(api,"agent.teams.spawn",{{"session_id",id},{"name","worker"},{"prompt","API_TEAM"}});
        CTEST_CHECK_MESSAGE(!child["is_error"].flag(),ii::json::serialize(child).data());
        const auto waited=call(api,"agent.teams.wait",{{"session_id",id},{"timeout_ms",2000}});
        CTEST_CHECK(waited["result"].object()["idle"].flag());
        const auto inbox=call(api,"agent.teams.inbox",{{"session_id",id}})["result"].object();CTEST_CHECK(inbox["total"].int32()>0);
        const auto childId=child["result"].object()["session_id"].text();error([&]{call(api,"agent.teams.send",{{"session_id",childId},{"to","team-lead"},{"summary","forged"},{"message","forged"}});},ErrorCode::NotFound);
        CTEST_CHECK(!call(api,"agent.teams.delete",{{"session_id",id}})["is_error"].flag());
        CTEST_CHECK(api.isControlMethod("agent.teams.stop"));CTEST_CHECK(api.isControlMethod("agent.teams.send"));
    }
    void permissionsInspectionIsAuthenticatedAndCannotChangePolicy() {
        agent_ctest::Workspace root;auto config=options(root);a::PermissionSettingsOptions settings;settings.workingDirectory=config.workingDirectory;
        settings.inlineSettings={{"permissions",ii::json::Object{{"deny",ii::json::Array{"Write"}}}},{"env",ii::json::Object{{"secret","DO_NOT_DISCLOSE"}}}};
        auto policy=std::make_shared<a::SettingsPermissionPolicy>(settings);
        a::Api api(std::make_shared<Model>(),std::make_shared<a::ToolRegistry>(),policy,config);
        const auto id=call(api,"agent.sessions.create",{{"model","local"}}).field("session_id");
        const auto result=call(api,"agent.permissions.get",{{"session_id",id}});
        CTEST_COMPARE(result["provider"],"settings");CTEST_COMPARE(result["rules"].array()[0].object()["behavior"],"deny");
        CTEST_CHECK(!ii::json::serialize(result).contains("DO_NOT_DISCLOSE"));
        error([&]{call(api,"agent.permissions.get",{{"session_id",id}},secondToken);},ErrorCode::NotFound);
        error([&]{call(api,"agent.permissions.get",{{"session_id",id}},"invalid");},ErrorCode::Unauthorized);
        error([&]{call(api,"agent.permissions.get",{{"session_id",id},{"mode","bypassPermissions"}});},ErrorCode::InvalidArgument);
    }
    void liveProfilesShareHostConfigurationButRespectClientIdentity() {
        agent_ctest::Workspace root;auto config=options(root);config.subagentsEnabled=true;config.subagents.profiles.enabled=true;config.subagents.profiles.projectBoundary=config.workingDirectory;
        a::Api api(std::make_shared<Model>(),std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),config);
        const auto id=call(api,"agent.sessions.create",{{"model","local"}})["session_id"].text();
        auto catalog=call(api,"agent.agents.profiles",{{"session_id",id}});CTEST_CHECK(!catalog["is_error"].flag());CTEST_COMPARE(catalog["result"].object()["profiles"].array().size(),3);
        const auto dir=config.workingDirectory+"/.claude/agents";CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(dir));iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(dir+"/review.md");CTEST_CHECK(agent_files::openWrite(file,filePathForIO));agent_files::write(file,"---\nname: reviewer\ndescription: API profile\ntools: []\n---\nInspect provided facts.\n");file.close();
        catalog=call(api,"agent.agents.profiles",{{"session_id",id}});CTEST_COMPARE(catalog["result"].object()["profiles"].array().size(),4);
        const auto result=call(api,"agent.agents.run",{{"session_id",id},{"prompt","API_PROFILE"},{"subagent_type","reviewer"}});CTEST_CHECK(!result["is_error"].flag());CTEST_COMPARE(result["result"].object()["result"].object()["text"],"API_PROFILE");
        CTEST_THROWS(Error,call(api,"agent.agents.profiles",{{"session_id",id}},secondToken));
    }
    void childGenerationUsesHostOptionsIndependentlyOfParentRequests() {
        class OptionsModel final : public a::Model {
            a::ModelReply generate(const a::ModelRequest& r,const CancellationToken&,const TextCallback&) override {
                return {std::format("{}",r.generation.temperature)+":"+std::to_string(r.generation.maxTokens),{}};
            }
        };
        agent_ctest::Workspace root;auto o=options(root);o.subagentsEnabled=true;
        o.subagents.generation.temperature=0.31;o.subagents.generation.maxTokens=77;
        a::Api api(std::make_shared<OptionsModel>(),std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),o);
        const auto id=call(api,"agent.sessions.create",{{"model","local"}}).field("session_id");
        const auto child=call(api,"agent.agents.run",{{"session_id",id},{"prompt","report settings"}});
        CTEST_CHECK(!child["is_error"].flag());CTEST_COMPARE(child["result"].object()["result"].object()["text"],"0.31:77");
        const auto parent=call(api,"agent.run",{{"session_id",id},{"prompt","report settings"},{"options",ii::json::Object{{"temperature",0.2},{"max_tokens",99}}}});
        CTEST_COMPARE(parent["text"],"0.2:99");
        CTEST_CHECK(call(api,"agent.agents.run",{{"session_id",id},{"prompt","replace settings"},{"options",ii::json::Object{{"temperature",1.0}}}})["is_error"].flag());
    }
    void subagentControlsAreAuthenticatedAndRemainResponsive() {
        agent_ctest::Workspace root; auto o=options(root); o.subagentsEnabled=true;
        o.maxConcurrentRequests=1; o.maxQueuedRequests=0;
        auto model=std::make_shared<Model>();
        a::Api api(model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),o);
        const auto id=call(api,"agent.sessions.create",{{"model","local"}}).field("session_id");
        CTEST_CHECK(call(api,"agent.info")["subagents_enabled"].flag());
        auto launched=call(api,"agent.agents.run",{{"session_id",id},{"prompt","wait"},{"run_in_background",true}});
        CTEST_CHECK(!launched["is_error"].flag()); const auto child=launched["result"].object().field("agentId");
        CTEST_WAIT_DEFAULT(model->waiting.load());
        CTEST_THROWS(Error,call(api,"agent.agents.list",{{"session_id",id}},secondToken));
        const auto other=call(api,"agent.sessions.create",{{"model","local"}},secondToken).field("session_id");
        auto foreign=call(api,"agent.agents.output",{{"session_id",other},{"agent_id",child}},secondToken);
        CTEST_CHECK(foreign["is_error"].flag());
        auto waiting=api.dispatch("agent.agents.output",{{"session_id",id},{"agent_id",child},{"block",true},{"timeout_ms",2000}},firstToken);
        auto stopped=call(api,"agent.agents.stop",{{"session_id",id},{"agent_id",child}}); CTEST_CHECK(!stopped["is_error"].flag());
        CTEST_CHECK(waiting.result.wait_for(3s)==std::future_status::ready);
        CTEST_COMPARE(waiting.result.get().object()["result"].object()["status"],"cancelled");
        CTEST_COMPARE(call(api,"agent.inputs.list",{{"session_id",id}})["count"],1);
        auto resumed=call(api,"agent.agents.run",{{"session_id",id},{"resume",child},{"prompt","continue"}});
        CTEST_CHECK(!resumed["is_error"].flag()); CTEST_COMPARE(resumed["result"].object()["status"],"completed");
        CTEST_CHECK(call(api,"agent.sessions.get",{{"session_id",id}})["messages"].array().empty());
    }
    void skillsAreClientScopedAndRunWithoutPlaceholderPrompt() {
        for(bool fork:{false,true}) {
        agent_ctest::Workspace root; auto o = options(root);
        o.subagentsEnabled=fork;
        const auto dir = o.workingDirectory + "/.claude/skills/inspect"; CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(dir));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(dir + "/SKILL.md"); CTEST_CHECK(agent_files::openWrite(file,filePathForIO));
        agent_files::write(file,std::string("---\ndescription: Inspect\ndisable-model-invocation: true\n")+(fork?"context: fork\n":"")+"---\nSKILL_API $ARGUMENTS"); file.close();
        a::Api api(std::make_shared<Model>(), std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        CTEST_CHECK(call(api, "agent.info")["skills_enabled"].flag());
        auto catalog = call(api, "agent.skills.list", {{"session_id", id}}); CTEST_COMPARE(catalog["skills"].array().size(), 1);
        CTEST_CHECK(!catalog["skills"].array()[0].object().contains("content"));
        error([&] { call(api, "agent.skills.list", {{"session_id", id}}, secondToken); }, ErrorCode::NotFound);
        error([&] { call(api, "agent.skills.list", {{"session_id", id}}, "invalid"); }, ErrorCode::Unauthorized);
        error([&] { call(api, "agent.run", {{"session_id", id}, {"skill", 4}}); }, ErrorCode::InvalidArgument);
        const auto run = call(api, "agent.run", {{"session_id", id}, {"skill", "inspect"}, {"skill_arguments", "literal args"}});
        CTEST_COMPARE(run["status"], "completed"); CTEST_CHECK(run["text"].text().contains("SKILL_API literal args"));
        CTEST_COMPARE(run["session_id"],id);
        if(fork) {
            const auto jobs=call(api,"agent.agents.list",{{"session_id",id}})["result"].object()["agents"].array();CTEST_COMPARE(jobs.size(),1);
            const auto messages=call(api,"agent.sessions.get",{{"session_id",id}})["messages"].array();CTEST_COMPARE(messages.size(),2);
            CTEST_CHECK(!messages[0].object()["text"].text().contains("SKILL_API"));
        }
        error([&] { call(api, "agent.inputs.run", {{"session_id", id}, {"skill", "inspect"}}); }, ErrorCode::InvalidArgument);
        o.engine.skills.enabled = false; api.close();
        a::Api disabled(std::make_shared<Model>(), std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        CTEST_CHECK(!call(disabled, "agent.info")["skills_enabled"].flag());
        CTEST_CHECK(call(disabled, "agent.skills.list", {{"session_id", id}})["skills"].array().empty());
        CTEST_COMPARE(call(disabled, "agent.run", {{"session_id", id}, {"skill", "inspect"}})["error_code"], "runtime_unavailable");
        }
    }
    void inputsReachAnActiveRunWithoutAnAvailableRunWorker() {
        agent_ctest::Workspace root; auto o = options(root); o.maxConcurrentRequests = 1; o.maxQueuedRequests = 0;
        auto model = std::make_shared<Model>();
        a::Api api(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        auto run = api.dispatch("agent.run", {{"session_id", id}, {"prompt", "wait"}}, firstToken);
        CTEST_WAIT_VERIFY(model->waiting.load(), 3000);
        error([&] { call(api, "agent.inputs.enqueue", {{"session_id", id}, {"text", "wrong app"}}, secondToken); }, ErrorCode::NotFound);
        const auto input = call(api, "agent.inputs.enqueue", {{"session_id", id}, {"text", "urgent direction"}, {"priority", "now"}});
        CTEST_CHECK(!input["input"].object()["id"].text().empty());
        CTEST_CHECK(run.result.wait_for(3s) == std::future_status::ready);
        const auto answer = run.result.get().object(); CTEST_COMPARE(answer["status"], "completed");
        CTEST_CHECK(answer["text"].text().ends_with("urgent direction"));
        CTEST_COMPARE(call(api, "agent.inputs.list", {{"session_id", id}})["count"].int32(), 0);
        auto queued = call(api, "agent.inputs.enqueue", {{"session_id", id}, {"text", "keep across restart"}})["input"].object();
        api.close();
        a::Api restored(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        CTEST_COMPARE(call(restored, "agent.inputs.list", {{"session_id", id}})["inputs"].array()[0].object()["id"], queued["id"]);
        const auto fork = call(restored, "agent.sessions.fork", {{"session_id", id}}).field("session_id");
        CTEST_COMPARE(call(restored, "agent.inputs.list", {{"session_id", fork}})["count"].int32(), 0);
        CTEST_COMPARE(call(restored, "agent.inputs.run", {{"session_id", id}})["status"], "completed");
        error([&] { call(restored, "agent.inputs.remove", {{"session_id", id}, {"input_id", queued["id"]}}); }, ErrorCode::NotFound);
    }
    void shellOutputHonorsApiDeadlineWithoutStoppingCommand() {
#if (!(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)) || TARGET_OS_IPHONE || defined(__ANDROID__)
        agent_ctest::skip("Background shell execution requires a desktop host");
#endif
        agent_ctest::Workspace root; auto o = options(root); o.requestTimeoutMs = 200;
        auto shells = std::make_shared<a::ShellTasks>(o.workingDirectory, root.join("shell-state"));
        auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, o.workingDirectory, shells);
        a::Api api(std::make_shared<Model>(), registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass), o);
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        const auto task = call(api, "agent.shell.start", {{"session_id", id}, {"command", "sleep 30"}})["result"].object().field("backgroundTaskId");
        error([&] { call(api, "agent.shell.output", {{"session_id", id}, {"task_id", task}, {"timeout", 1000}}); }, ErrorCode::Timeout);
        CTEST_COMPARE(shells->output(id.text(), task.text(), false, 0, 0, 1024)["task"].object()["status"], "running");
        shells->stop(id.text(), task.text());
    }
    void backgroundShellsAreAuthenticatedAndControlledDuringRuns() {
#if (!(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)) || TARGET_OS_IPHONE || defined(__ANDROID__)
        agent_ctest::skip("Background shell execution requires a desktop host");
#endif
        agent_ctest::Workspace root; auto o = options(root); auto model = std::make_shared<Model>();
        auto shells = std::make_shared<a::ShellTasks>(o.workingDirectory, root.join("shell-state"));
        auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, o.workingDirectory, shells);
        auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::DontAsk,
            std::vector<a::PermissionRule>{{"Bash", a::PermissionBehavior::Allow}});
        a::Api api(model, registry, policy, o);
        CTEST_CHECK(call(api, "agent.info")["background_tasks_enabled"].flag());
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        auto run = api.dispatch("agent.run", {{"session_id", id}, {"prompt", "wait"}}, firstToken);
        CTEST_WAIT_VERIFY(model->waiting.load(), 3000);
        const auto started = call(api, "agent.shell.start", {{"session_id", id}, {"command", "printf api-background; sleep 30"}});
        CTEST_CHECK(!started["is_error"].flag()); const auto task = started["result"].object().field("backgroundTaskId");
        CTEST_CHECK(!task.text().empty());
        error([&] { call(api, "agent.shell.output", {{"session_id", id}, {"task_id", task}}, secondToken); }, ErrorCode::NotFound);
        error([&] { call(api, "agent.shell.list", {{"session_id", id}}, "bad-token"); }, ErrorCode::Unauthorized);
        const auto another = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        CTEST_CHECK(call(api, "agent.shell.stop", {{"session_id", another}, {"task_id", task}})["is_error"].flag());
        auto waiting = api.dispatch("agent.shell.output", {{"session_id", id}, {"task_id", task}, {"timeout", 30000}}, firstToken);
        const auto stop = call(api, "agent.shell.stop", {{"session_id", id}, {"task_id", task}});
        CTEST_CHECK(!stop["is_error"].flag());
        CTEST_COMPARE(waiting.result.get().object()["result"].object()["task"].object()["status"], "killed");
        CTEST_COMPARE(call(api, "agent.shell.list", {{"session_id", id}})["result"].object()["tasks"].array().size(), 1);
        call(api, "agent.cancel", {{"request_id", run.requestId}}); CTEST_COMPARE(run.result.get().object()["status"], "cancelled");
    }
    void taskStateIsAuthenticatedAndAccessibleDuringRuns() {
        agent_ctest::Workspace root; auto o = options(root); o.engine.taskToolsEnabled = true;
        auto model = std::make_shared<Model>();
        auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Default,
            std::vector<a::PermissionRule>{{"TaskUpdate", a::PermissionBehavior::Deny}});
        a::Api api(model, std::make_shared<a::ToolRegistry>(), policy, o);
        CTEST_CHECK(call(api, "agent.info")["task_tools_enabled"].flag());
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        auto run = api.dispatch("agent.run", {{"session_id", id}, {"prompt", "wait"}}, firstToken);
        CTEST_WAIT_VERIFY(model->waiting.load(), 3000);
        const ii::json::Object input{{"session_id", id}, {"subject", "Verify"}, {"description", "Check the actual result"}};
        const auto created = call(api, "agent.tasks.create", input);
        CTEST_CHECK(!created["is_error"].flag()); CTEST_COMPARE(created["result"].object()["task"].object()["id"], "1");
        error([&] { call(api, "agent.tasks.list", {{"session_id", id}}, secondToken); }, ErrorCode::NotFound);
        error([&] { call(api, "agent.tasks.create", input, "invalid"); }, ErrorCode::Unauthorized);
        auto changed = call(api, "agent.tasks.update", {{"session_id", id}, {"taskId", "1"}, {"status", "completed"}});
        CTEST_CHECK(changed["is_error"].flag());
        CTEST_CHECK(call(api, "agent.tasks.create", {{"session_id", id}, {"subject", "no description"}})["is_error"].flag());
        CTEST_COMPARE(call(api, "agent.tasks.list", {{"session_id", id}})["result"].object()["tasks"].array().size(), 1);
        const ii::json::Array todos{ii::json::Object{{"content", "Test"}, {"activeForm", "Testing"}, {"status", "pending"}}};
        CTEST_CHECK(!call(api, "agent.todos.write", {{"session_id", id}, {"todos", todos}})["is_error"].flag());
        CTEST_COMPARE(call(api, "agent.todos.get", {{"session_id", id}})["result"].object()["todos"].array(), todos);
        call(api, "agent.cancel", {{"request_id", run.requestId}});
        CTEST_COMPARE(run.result.get().object()["status"], "cancelled");
        api.close();
        a::Api reopened(model, std::make_shared<a::ToolRegistry>(), policy, o);
        CTEST_COMPARE(call(reopened, "agent.tasks.list", {{"session_id", id}})["result"].object()["tasks"].array().size(), 1);
    }
    void manualCompactionUsesAuthenticatedRunLifecycle() {
        agent_ctest::Workspace root; auto o = options(root); auto model = std::make_shared<Model>(); model->budgets = true;
        a::Api api(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        call(api, "agent.run", {{"session_id", id}, {"prompt", std::string(1000, 'a')}});
        call(api, "agent.run", {{"session_id", id}, {"prompt", std::string(1000, 'b')}});
        call(api, "agent.run", {{"session_id", id}, {"prompt", "current input"}});
        const ii::json::Object p{{"session_id", id}, {"instructions", "Keep pending work and source IDs"}};
        error([&] { call(api, "agent.sessions.compact", p, secondToken); }, ErrorCode::NotFound);
        model->waitForSummary = true;
        auto pending = api.dispatch("agent.sessions.compact", p, firstToken);
        CTEST_WAIT_VERIFY(model->waiting.load(), 3000);
        CTEST_COMPARE(call(api, "agent.status", {{"request_id", pending.requestId}}).field("state").text(), "running");
        call(api, "agent.cancel", {{"request_id", pending.requestId}});
        CTEST_COMPARE(pending.result.get().object().field("status").text(), "cancelled");
        CTEST_COMPARE(call(api, "agent.sessions.get", {{"session_id", id}}).field("compaction_count").int32(-1), 0);
        model->waitForSummary = false;
        const auto result = call(api, "agent.sessions.compact", p);
        CTEST_COMPARE(result.field("status").text(), "completed"); CTEST_COMPARE(result.field("turns").int32(-1), 0);
        CTEST_COMPARE(result.field("usage").object().field("compactions").int32(), 1);
        const auto session = call(api, "agent.sessions.get", {{"session_id", id}});
        CTEST_COMPARE(session.field("message_count").int32(), 6); CTEST_COMPARE(session.field("compaction_count").int32(), 1);
        CTEST_CHECK(!session.field("compaction").object().field("summary").text().empty());
        error([&] { call(api, "agent.sessions.compact", {{"session_id", id}, {"workspace", root.path()}}); }, ErrorCode::InvalidArgument);
    }
    void projectContextIsAuthenticatedAndWorkspaceBound() {
        agent_ctest::Workspace root; auto o = options(root); auto model = std::make_shared<Model>();
        auto put = [](const std::string& path, const std::string& text) { iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent()); iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path); CTEST_CHECK(agent_files::openWrite(f,fPathForIO)); CTEST_COMPARE(agent_files::write(f,text), text.size()); };
        put(iiFileProvider::fsio::PathInfo(o.workingDirectory).join("AGENTS.md"), "Root rule");
        put(iiFileProvider::fsio::PathInfo(o.workingDirectory).join("src/AGENTS.md"), "Nested rule");
        a::Api api(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        const ii::json::Object scope{{"session_id", id}, {"context_paths", ii::json::Array{"src/new.cpp"}}};
        CTEST_COMPARE(call(api, "agent.context.get", scope).field("files").array().size(), 2);
        error([&] { call(api, "agent.context.get", scope, secondToken); }, ErrorCode::NotFound);
        error([&] { call(api, "agent.context.get", scope, "wrong"); }, ErrorCode::Unauthorized);
        error([&] { call(api, "agent.context.get", {{"session_id", id}, {"context_paths", ii::json::Array{"../private"}}}); }, ErrorCode::InvalidArgument);
        error([&] { call(api, "agent.context.get", {{"session_id", id}, {"context_paths", "src/new.cpp"}}); }, ErrorCode::InvalidArgument);
        error([&] { call(api, "agent.context.get", {{"session_id", id}, {"context_paths", ii::json::Array{1}}}); }, ErrorCode::InvalidArgument);
        auto run = scope; run["prompt"] = "inspect rules";
        CTEST_CHECK(call(api, "agent.run", run).field("text").text().contains("Nested rule"));
        CTEST_COMPARE(call(api, "agent.context.get", {{"session_id", id}}).field("files").array().size(), 2);
        auto invalid = o; invalid.engine.projectContext.rootDirectory = root.path();
        error([&] { a::Api rejected(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), invalid); }, ErrorCode::InvalidArgument);
    }
    void authenticationIsolationAndRestart() {
        agent_ctest::Workspace root; auto o = options(root); auto model = std::make_shared<Model>();
        const auto registry = std::make_shared<a::ToolRegistry>(); auto policy = std::make_shared<a::RulePolicy>();
        std::string id;
        {
            a::Api api(model, registry, policy, o);
            error([&] { call(api, "agent.info", {}, "wrong"); }, ErrorCode::Unauthorized);
            CTEST_COMPARE(call(api, "agent.info")["client_id"].text(), "society");
            id = call(api, "agent.sessions.create", {{"model", "fixture"}, {"system", "private instruction"}})["session_id"].text();
            CTEST_CHECK(!id.empty());
            CTEST_COMPARE(call(api, "agent.run", {{"session_id", id}, {"prompt", "first"}})["text"].text(), "first");
            error([&] { call(api, "agent.sessions.get", {{"session_id", id}}, secondToken); }, ErrorCode::NotFound);
            CTEST_COMPARE(call(api, "agent.sessions.list", {}, secondToken)["sessions"].array().size(), 0);
            error([&] { call(api, "agent.sessions.create", {{"model", "fixture"}, {"workspace", root.path()}}); }, ErrorCode::InvalidArgument);
        }
        a::Api restored(model, registry, policy, o);
        CTEST_COMPARE(call(restored, "agent.sessions.list")["sessions"].array().size(), 1);
        CTEST_COMPARE(call(restored, "agent.run", {{"session_id", id}, {"prompt", "second"}})["text"].text(), "first|second");
    }
    void cancellationAndAdmission() {
        agent_ctest::Workspace root; auto o = options(root); o.maxConcurrentRequests = 1; o.maxQueuedRequests = 0;
        auto model = std::make_shared<Model>();
        a::Api api(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        auto pending = api.dispatch("agent.run", {{"session_id", id}, {"prompt", "wait"}}, firstToken);
        CTEST_WAIT_DEFAULT(model->waiting.load());
        error([&] { call(api, "agent.info"); }, ErrorCode::QueueFull);
        error([&] { call(api, "agent.cancel", {{"request_id", pending.requestId}}, secondToken); }, ErrorCode::NotFound);
        CTEST_CHECK(call(api, "agent.cancel", {{"request_id", pending.requestId}})["cancel_requested"].flag());
        CTEST_CHECK(pending.result.wait_for(3s) == std::future_status::ready);
        CTEST_CHECK(model->cancelled.load());
        CTEST_COMPARE(pending.result.get().object()["status"].text(), "cancelled");
    }
    void forkPreservesCompleteBoundary() {
        agent_ctest::Workspace root; a::SessionStore store(root.path());
        const auto original = store.create("fixture", "system", root.path());
        {
            auto lease = store.acquire(original.id);
            lease->append({"u", a::MessageRole::User, "read"});
            lease->append({"a", a::MessageRole::Assistant, {}, {{"call", "Read", {{"path", "value"}}}}});
            lease->append({"t", a::MessageRole::Tool, "observed", {}, "call"});
            lease->append({"done", a::MessageRole::Assistant, "answer"});
            error([&] { store.fork(original.id); }, ErrorCode::ModelInUse);
        }
        error([&] { store.fork(original.id, "a"); }, ErrorCode::InvalidArgument);
        error([&] { store.fork(original.id, "missing"); }, ErrorCode::NotFound);
        const auto fork = store.fork(original.id, "t");
        CTEST_CHECK(fork.id != original.id); CTEST_COMPARE(fork.messages.size(), 3);
        CTEST_CHECK(a::pendingToolCalls(fork.messages).empty()); CTEST_COMPARE(store.list().size(), 2);
        CTEST_COMPARE(store.load(original.id).messages.size(), 4); CTEST_COMPARE(store.load(fork.id).messages, fork.messages);
        auto lease = store.acquire(fork.id); lease->append({"next", a::MessageRole::User, "continue"});
        CTEST_COMPARE(store.load(original.id).messages.size(), 4);
    }
    void runAdmissionStillValidatesTranscriptBody() {
        agent_ctest::Workspace root; auto o = options(root); auto model = std::make_shared<Model>();
        a::Api api(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}})["session_id"].text();
        agent_files::DirectoryWalk files(o.stateDirectory,{.prefix="transcript.jsonl",.suffix="transcript.jsonl",.kind=iiFileProvider::fsio::Listing::Kind::files},true);
        CTEST_CHECK(files.hasNext()); const auto transcript = files.next(); CTEST_CHECK(!files.hasNext());
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(transcript); CTEST_CHECK(agent_ctest::openAppend(file,filePathForIO));
        const std::string invalid("{\"type\":\"message\",\"parent_id\":\"missing\"}\n");
        CTEST_COMPARE(agent_files::write(file,invalid), std::int64_t(invalid.size())); file.close();
        const auto result = call(api, "agent.run", {{"session_id", id}, {"prompt", "wait"}});
        CTEST_COMPARE(result["error_code"], "protocol_error"); CTEST_COMPARE(result["status"], "failed");
        CTEST_CHECK(!model->waiting.load());
    }
    void limitsQueueAndPrivateState() {
        agent_ctest::Workspace root; auto o = options(root); auto model = std::make_shared<Model>();
        auto registry = std::make_shared<a::ToolRegistry>(); auto policy = std::make_shared<a::RulePolicy>();
        auto bad = o; bad.workingDirectory = iiFileProvider::fsio::text(std::filesystem::current_path().root_path());
        error([&] { a::Api api(model, registry, policy, bad); }, ErrorCode::InvalidArgument);
        bad = o; bad.stateDirectory = iiFileProvider::fsio::PathInfo(o.workingDirectory).join("state");
        error([&] { a::Api api(model, registry, policy, bad); }, ErrorCode::InvalidArgument);
        o.maxConcurrentRequests = 1; o.maxQueuedRequests = 1; o.maxSessionsPerClient = 2; o.requestTimeoutMs = 150;
        a::Api api(model, registry, policy, o);
        error([&] { a::Api duplicate(model, registry, policy, o); }, ErrorCode::AlreadyExists);
        const auto id = call(api, "agent.sessions.create", {{"model", "fixture"}}).field("session_id");
        const auto fork = call(api, "agent.sessions.fork", {{"session_id", id}}).field("session_id"); CTEST_CHECK(id != fork);
        error([&] { call(api, "agent.sessions.create", {{"model", "fixture"}}); }, ErrorCode::ResourceLimit);
        const auto page = call(api, "agent.sessions.list", {{"limit", 1}}); CTEST_COMPARE(page["sessions"].array().size(), 1);
        const auto next = call(api, "agent.sessions.list", {{"cursor", page.field("next_cursor")}, {"limit", 1}});
        CTEST_COMPARE(next["sessions"].array().size(), 1); CTEST_CHECK(!next.contains("next_cursor"));
        auto active = api.dispatch("agent.run", {{"session_id", id}, {"prompt", "wait"}}, firstToken); CTEST_WAIT_DEFAULT(model->waiting.load());
        auto queued = api.dispatch("agent.sessions.create", {{"model", "fixture"}}, secondToken); queued.cancel();
        try {
            CTEST_COMPARE(call(api, "agent.status", {{"request_id", active.requestId}})["state"].text(), "running");
        } catch (const Error& e) {
            // The deliberate 150 ms deadline may expire before this status
            // request is scheduled. Completion removes active request IDs.
            CTEST_COMPARE(e.code(), ErrorCode::NotFound);
            CTEST_CHECK(active.result.wait_for(1s) == std::future_status::ready);
        }
        error([&] { (void)active.result.get(); }, ErrorCode::Timeout);
        error([&] { (void)queued.result.get(); }, ErrorCode::Cancelled);
        CTEST_COMPARE(call(api, "agent.sessions.list", {}, secondToken)["sessions"].array().size(), 0);
        api.close(); error([&] { call(api, "agent.info"); }, ErrorCode::ShuttingDown);
    }
    void forkCopiesArtifactsAndOversizedHeaderIsAtomic() {
        agent_ctest::Workspace root; a::SessionStore store(root.path(), 1024);
        error([&] { store.create("fixture", std::string(2048, 'x'), root.path()); }, ErrorCode::ResourceLimit);
        CTEST_CHECK(store.list().empty());
        CTEST_COMPARE(iiFileProvider::fsio::PathInfo(root.path()).names({.kind=iiFileProvider::fsio::Listing::Kind::directories}).size(), 0);
        const auto source = store.create("fixture", {}, root.path());
        { auto lease = store.acquire(source.id); iiFileProvider::fsio::ensureDirectory(lease->artifactsDirectory());
            iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(lease->artifactsDirectory()).join("result.txt")); CTEST_CHECK(agent_files::openWrite(file,filePathForIO)); agent_files::write(file,"observation"); }
        const auto child=store.fork(source.id);iiFileProvider::native::Device copy(false); const auto copyPathForIO=iiFileProvider::fsio::path(root.join(child.id+"/artifacts/result.txt"));
        CTEST_CHECK(agent_files::openRead(copy,copyPathForIO));CTEST_COMPARE(agent_files::read(copy,copy.size()),"observation");
        CTEST_COMPARE(store.list().size(), 2);
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    AgentApiTests tests;
    runner.run("graphqlDirectApiUsesOwnedSessionsAndPermission", [&] { tests.graphqlDirectApiUsesOwnedSessionsAndPermission(); });
    runner.run("teamRoutesUseAuthenticatedSessionIdentity", [&] { tests.teamRoutesUseAuthenticatedSessionIdentity(); });
    runner.run("permissionsInspectionIsAuthenticatedAndCannotChangePolicy", [&] { tests.permissionsInspectionIsAuthenticatedAndCannotChangePolicy(); });
    runner.run("liveProfilesShareHostConfigurationButRespectClientIdentity", [&] { tests.liveProfilesShareHostConfigurationButRespectClientIdentity(); });
    runner.run("childGenerationUsesHostOptionsIndependentlyOfParentRequests", [&] { tests.childGenerationUsesHostOptionsIndependentlyOfParentRequests(); });
    runner.run("subagentControlsAreAuthenticatedAndRemainResponsive", [&] { tests.subagentControlsAreAuthenticatedAndRemainResponsive(); });
    runner.run("skillsAreClientScopedAndRunWithoutPlaceholderPrompt", [&] { tests.skillsAreClientScopedAndRunWithoutPlaceholderPrompt(); tests.builtinIsoSkillIsAvailableThroughAuthenticatedApi(); });
    runner.run("inputsReachAnActiveRunWithoutAnAvailableRunWorker", [&] { tests.inputsReachAnActiveRunWithoutAnAvailableRunWorker(); });
    runner.run("shellOutputHonorsApiDeadlineWithoutStoppingCommand", [&] { tests.shellOutputHonorsApiDeadlineWithoutStoppingCommand(); });
    runner.run("backgroundShellsAreAuthenticatedAndControlledDuringRuns", [&] { tests.backgroundShellsAreAuthenticatedAndControlledDuringRuns(); });
    runner.run("taskStateIsAuthenticatedAndAccessibleDuringRuns", [&] { tests.taskStateIsAuthenticatedAndAccessibleDuringRuns(); });
    runner.run("manualCompactionUsesAuthenticatedRunLifecycle", [&] { tests.manualCompactionUsesAuthenticatedRunLifecycle(); });
    runner.run("projectContextIsAuthenticatedAndWorkspaceBound", [&] { tests.projectContextIsAuthenticatedAndWorkspaceBound(); });
    runner.run("authenticationIsolationAndRestart", [&] { tests.authenticationIsolationAndRestart(); });
    runner.run("cancellationAndAdmission", [&] { tests.cancellationAndAdmission(); });
    runner.run("forkPreservesCompleteBoundary", [&] { tests.forkPreservesCompleteBoundary(); });
    runner.run("runAdmissionStillValidatesTranscriptBody", [&] { tests.runAdmissionStillValidatesTranscriptBody(); });
    runner.run("limitsQueueAndPrivateState", [&] { tests.limitsQueueAndPrivateState(); });
    runner.run("forkCopiesArtifactsAndOversizedHeaderIsAtomic", [&] { tests.forkCopiesArtifactsAndOversizedHeaderIsAtomic(); });
    return runner.result();
}
