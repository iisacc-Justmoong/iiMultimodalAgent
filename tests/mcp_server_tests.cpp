#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include <format>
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
#include <set>
#include <cstdint>
#include <memory>
#include <AgentFiles.h>
#include "native_link.h"
#include <iiMultimodalAgent/mcp/Server.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iiMultimodalAgent/agent/ShellTasks.h>
#include <iiMultimodalAgent/agent/Subagents.h>
#include <iiMultimodalAgent/agent/Teams.h>
#include <iiMultimodalAgent/agent/PermissionSettings.h>
#include <iiMultimodalAgent/agent/GraphQL.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <chrono>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
using namespace std::chrono_literals;
namespace m = iiMultimodalAgent::mcp;
namespace a = iiMultimodalAgent::agent;
namespace {
ii::json::Object request(int id, std::string method, ii::json::Object params = {}) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}};
}
ii::json::Object tool(std::string name) { return {{"name", name}, {"inputSchema", ii::json::Object{{"type", "object"}}}}; }
m::ServerOptions options() {
    m::ServerOptions o;
    o.lists["tools/list"] = [](const auto&) { return ii::json::Array{tool("echo")}; };
    o.handlers["tools/call"] = [](const ii::json::Object& p, const m::ServerRequestContext& c) {
        c.cancellation.throwIfCancelled();
        c.progress({{"progress", 1}, {"total", 2}});
        c.progress({{"progress", 2}, {"total", 2}});
        return ii::json::Object{{"content", ii::json::Array{ii::json::Object{{"type", "text"}, {"text", p["arguments"].object()["text"].text()}}}},
            {"structuredContent", p["arguments"].object()}, {"_meta", ii::json::Object{{"app", "fixture"}}}};
    };
    o.requestTimeoutMs = 2000;
    return o;
}
ii::json::Object next(m::ServerSession& s, int expectedId = -1) {
    // Some requests persist provider-backed state or create a child agent.
    // Their correctness is independent of a two-second external-drive deadline.
    auto messages = s.takeMessages(10000);
    if (messages.size() != 1) {
        ii::json::Array frames; for (const auto& message : messages) frames.push_back(message);
    throw std::runtime_error(std::format("Expected one response for {}, received {}: {}",expectedId,messages.size(),ii::json::serialize(frames)));
    }
    return messages[0].object();
}
void initialize(m::ServerSession& s, ii::json::Object caps = {}, std::string version = "2025-11-25") {
    s.receive(request(1, "initialize", {{"protocolVersion", version}, {"capabilities", caps},
        {"clientInfo", ii::json::Object{{"name", "test-client"}, {"version", "1"}}}}));
    const auto result = next(s, 1)["result"].object();
    if (result["protocolVersion"] != version) throw std::runtime_error("Handshake failed");
    s.receive({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
}
ii::json::Object call(m::ServerSession& s, int id, std::string name, ii::json::Object args = {}) {
    s.receive(request(id, "tools/call", {{"name", name}, {"arguments", args}}));
    return next(s, id)["result"].object();
}
class HistoryModel final : public a::Model {
public:
    std::atomic_bool waiting = false, released = false, forceWaiting = false;
    std::optional<ContextBudget> measure(const a::ModelRequest& r, const CancellationToken&) override {
        std::int64_t count = 100 + r.systemPrompt.size() + r.tools.size() * 40;
        for (const auto& message : r.messages) count += message.text.size() + 10;
        return ContextBudget{count, 16384};
    }
    a::ModelReply generate(const a::ModelRequest& r, const CancellationToken& token, const TextCallback&) override {
        token.throwIfCancelled();
        if (forceWaiting || (!r.messages.empty() && r.messages.back().text == "hold")) {
            waiting = true;
            while (!released && !token.isCancelled()) std::this_thread::sleep_for(1ms);
            token.throwIfCancelled();
        }
        if (r.summarizing) return {"MCP conversation summary with preserved source observations", {}, {100, 10, 0, 0}};
        std::vector<std::string> history;
        for (const auto& m : r.messages) if (m.role == a::MessageRole::User) history.push_back(m.text);
        return {ii::core::join_fields(history, '|'), {}, {}};
    }
};
class SkillGraphQLModel final : public a::Model {
public:
    a::ModelReply generate(const a::ModelRequest& r,const CancellationToken& token,const TextCallback&) override {
        token.throwIfCancelled();
        if(!r.messages.empty() && r.messages.back().role==a::MessageRole::Tool)
            return {"SKILL_QUERY "+r.messages.back().text};
        for(const auto& message:r.messages)
            if(message.role==a::MessageRole::User && message.text.contains("INTEGRATED_SKILL ok"))
                return {{},{{"skill-query","GraphQL",{{"endpoint","fixture"},{"query","query { item }"}}}}};
        return {"unexpected"};
    }
};
}
class McpServerTests {
public:
    void graphqlCrudShellAndSkillShareTheMcpSession() {
        agent_ctest::Workspace root;const auto work=root.join("work");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work+"/.claude/skills/inspect"));
        iiFileProvider::native::Device skill(false); const auto skillPathForIO=iiFileProvider::fsio::path(work+"/.claude/skills/inspect/SKILL.md");CTEST_CHECK(agent_files::openWrite(skill,skillPathForIO));
        agent_files::write(skill,"---\ndescription: Inspect\ndisable-model-invocation: true\n---\nINTEGRATED_SKILL $ARGUMENTS");skill.close();
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);
        a::GraphQLOptions graph;graph.endpoints["fixture"]={"http://127.0.0.1/graphql","Bearer secret"};
        int requests=0;registry->add(a::graphQLTool(graph,[&](const auto& endpoint,const auto& payload,const auto&,int,int){
            ++requests;if(endpoint.authorization!="Bearer secret" || payload["query"]!="query { item }")throw std::runtime_error("Invalid GraphQL request");
            return ii::json::Object{{"data",ii::json::Object{{"item","ok"}}}};
        }));
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);auto model=std::make_shared<SkillGraphQLModel>();
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("sessions");eo.toolSearch.enabled=false;
        auto engine=std::make_shared<a::Engine>(model,registry,policy,eo);
        a::McpServerOptions config;config.workingDirectory=work;config.engine=engine;config.model="fixture";
        m::ServerSession server(a::mcpServerOptions(registry,policy,config));initialize(server);
        CTEST_CHECK(!call(server,2,"Write",{{"path","file.txt"},{"content","first"}})["isError"].flag());
        CTEST_CHECK(!call(server,3,"Read",{{"path","file.txt"}})["isError"].flag());
        CTEST_CHECK(!call(server,4,"Edit",{{"path","file.txt"},{"old_string","first"},{"new_string","second"}})["isError"].flag());
        const auto result=call(server,5,"GraphQL",{{"endpoint","fixture"},{"query","query { item }"}});
        CTEST_CHECK_MESSAGE(!result["isError"].flag(),(ii::json::serialize(result)).c_str());
        CTEST_COMPARE(result["structuredContent"].object()["data"].object()["item"],"ok");CTEST_COMPARE(requests,1);
#if defined(__unix__) || defined(__APPLE__)
        const auto shell=call(server,6,"Bash",{{"command","printf integrated-cli"}});
        CTEST_CHECK_MESSAGE(!shell["isError"].flag(),(ii::json::serialize(shell)).c_str());
#endif
        CTEST_COMPARE(call(server,7,"iiLocalLLM.agent.skills.list")["structuredContent"].object()["skills"].array().size(),1);
        const auto invoked=call(server,8,"iiLocalLLM.agent.run",{{"skill","inspect"},{"skill_arguments","ok"}});
        CTEST_CHECK_MESSAGE(invoked["structuredContent"].object()["text"].text().contains("SKILL_QUERY"),(ii::json::serialize(invoked)).c_str());
        CTEST_COMPARE(requests,2);
        const auto removed=call(server,9,"Delete",{{"path","file.txt"}});
        CTEST_CHECK_MESSAGE(!removed["isError"].flag(),(ii::json::serialize(removed)).c_str());
        CTEST_CHECK(!agent_ctest::exists(work+"/file.txt"));server.close();
    }
    void procedureControlIsConnectionBoundAndAvailableDuringAgentRun() {
        agent_ctest::Workspace root;const auto workspace=root.join("workspace");iiFileProvider::fsio::ensureDirectory(workspace);
        auto model=std::make_shared<HistoryModel>();auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("sessions");eo.compaction.automatic=false;
        a::ProcedureOptions config;config.intercept={"model"};eo.procedures=std::make_shared<a::Procedures>(config);
        auto engine=std::make_shared<a::Engine>(model,registry,policy,eo);a::McpServerOptions options;options.workingDirectory=workspace;options.engine=engine;options.model="local";
        auto bridge=a::mcpServerOptions(registry,policy,options);m::ServerSession first(bridge),second(bridge);initialize(first);initialize(second);
        CTEST_CHECK(bridge.experimentalCapabilities.contains("iisacc/procedures"));
        first.receive(request(2,"tools/call",{{"name","iiLocalLLM.agent.run"},{"arguments",ii::json::Object{{"prompt","candidate"}}}}));
        std::string procedureId;int sequence=3;
        CTEST_WAIT_VERIFY(([&]{first.receive(request(sequence++,"iisacc/procedures/list"));const auto page=next(first)["result"].object();for(const auto& value:page["procedures"].array())if(value.object()["phase"]=="waiting"){procedureId=value.object()["procedure_id"].text();return true;}return false;})(),3000);
        const ii::json::Object response{{"action","replace"},{"output",ii::json::Object{{"text","MCP host return"},{"tool_calls",ii::json::Array{}}}}};
        second.receive(request(2,"iisacc/procedures/respond",{{"procedure_id",procedureId},{"response",response}}));CTEST_CHECK(next(second).contains("error"));
        first.receive(request(sequence,"iisacc/procedures/respond",{{"procedure_id",procedureId},{"response",response}}));
        bool acknowledged=false,finished=false;
        CTEST_WAIT_VERIFY(([&]{for(const auto& frame:first.takeMessages(100)){const auto message=frame.object();if(message["id"]==sequence)acknowledged=message["result"].object()["accepted"].flag();if(message["id"]==2)finished=message["result"].object()["structuredContent"].object()["text"]=="MCP host return";}return acknowledged&&finished;})(),3000);
        first.close();second.close();
    }
    void teamMcpRoutesBindOnlyTheCallingConnection(){
        agent_ctest::Workspace root;const auto work=root.join("work");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work));
        auto model=std::make_shared<HistoryModel>();auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("sessions");eo.toolSearch.enabled=false;eo.projectContext.enabled=false;
        a::TeamsOptions config;config.workingDirectory=work;auto teams=std::make_shared<a::Teams>(model,registry,policy,eo,config);a::Teams::attach(eo,teams);
        auto engine=std::make_shared<a::Engine>(model,registry,policy,eo);a::McpServerOptions bridge;bridge.workingDirectory=work;bridge.engine=engine;bridge.model="fixture";
        const auto server=a::mcpServerOptions(registry,policy,bridge);m::ServerSession first(server),second(server);initialize(first);initialize(second);
        first.receive(request(2,"tools/list"));const auto definitions=next(first)["result"].object()["tools"].array();int count=0;
        for(const auto& v:definitions){const auto t=v.object();if(t["name"].text().starts_with("iiLocalLLM.agent.teams.")){
            ++count;CTEST_CHECK(!t["inputSchema"].object()["properties"].object().contains("session_id"));
            if(t["name"]=="iiLocalLLM.agent.teams.spawn")CTEST_CHECK(std::ranges::contains(t["inputSchema"].object()["required"].array(), "name"));}}
        CTEST_COMPARE(count,8);
        const auto created=call(first,3,"iiLocalLLM.agent.teams.create",{{"team_name","mcp"}});CTEST_CHECK_MESSAGE(!created["isError"].flag(),ii::json::serialize(created).data());
        CTEST_CHECK(call(second,2,"iiLocalLLM.agent.teams.status")["structuredContent"].object()["team"].null());
        const auto child=call(first,4,"iiLocalLLM.agent.teams.spawn",{{"name","reader"},{"prompt","MCP_TEAM"}});CTEST_CHECK_MESSAGE(!child["isError"].flag(),ii::json::serialize(child).data());
        // Poll the observed child state; persistence can outlast one wait call.
        int waitRequest=1000;
        CTEST_WAIT_VERIFY(call(first,waitRequest++,"iiLocalLLM.agent.teams.wait",{{"timeout_ms",250}})
            ["structuredContent"].object()["idle"].flag(),10000);
        CTEST_CHECK(call(first,6,"iiLocalLLM.agent.teams.inbox")["structuredContent"].object()["total"].int32()>0);
        CTEST_CHECK(call(second,3,"iiLocalLLM.agent.teams.send",{{"to","reader"},{"summary","forged"},{"message","foreign"}})["isError"].flag());
        CTEST_CHECK(call(second,4,"iiLocalLLM.agent.teams.status",{{"session_id",child["structuredContent"].object()["session_id"]}})["isError"].flag());
        CTEST_CHECK(server.controlHandlers.contains("iisacc/teams/status"));
        model->forceWaiting=true;
        first.receive(request(40,"tools/call",{{"name","iiLocalLLM.agent.run"},{"arguments",ii::json::Object{{"prompt","hold"}}}}));CTEST_WAIT_DEFAULT(model->waiting.load());
        first.receive(request(41,"iisacc/teams/status"));const auto control=next(first);CTEST_COMPARE(control["id"],41);
        CTEST_COMPARE(control["result"].object()["structuredContent"].object()["team"].object()["team_name"],"mcp");
        model->released=true;CTEST_COMPARE(next(first)["id"],40);
        CTEST_CHECK(!call(first,7,"iiLocalLLM.agent.teams.delete")["isError"].flag());first.close();second.close();engine->close();teams->close();
    }
    void clearControlInterruptsActiveRunAndDoesNotAcceptForeignSessionIds() {
        agent_ctest::Workspace root;auto registry=std::make_shared<a::ToolRegistry>();auto model=std::make_shared<HistoryModel>();
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);a::EngineOptions engineConfig{.decision={.enabled=false}};engineConfig.sessionsDirectory=root.join("sessions");
        std::vector<std::string> starts;engineConfig.hooks.push_back([&](const a::HookInput& input,const CancellationToken&){
            if(input.kind==a::HookKind::SessionStart)starts.push_back(input.context["source"].text());return a::HookResult{};});
        auto engine=std::make_shared<a::Engine>(model,registry,policy,engineConfig);
        a::McpServerOptions config;config.workingDirectory=root.path();config.engine=engine;config.model="fixture";
        auto options=a::mcpServerOptions(registry,policy,config);m::ServerSession first(options),second(options);initialize(first);initialize(second);
        CTEST_CHECK(call(second,2,"iiLocalLLM.agent.clear")["isError"].flag());
        first.receive(request(2,"tools/call",{{"name","iiLocalLLM.agent.run"},{"arguments",ii::json::Object{{"prompt","hold"}}}}));
        CTEST_WAIT_DEFAULT(model->waiting.load());
        first.receive(request(3,"tools/call",{{"name","iiLocalLLM.agent.clear"},{"arguments",ii::json::Object{}}}));
        ii::json::Object run,cleared;auto timer=std::chrono::steady_clock::now();timer=std::chrono::steady_clock::now();
        while((run.empty()||cleared.empty())&&std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-timer).count()<3000)for(const auto& value:first.takeMessages(20)) {
            const auto message=value.object();if(message["id"]==2)run=message;if(message["id"]==3)cleared=message["result"].object();
        }
        model->released=true;
        CTEST_CHECK_MESSAGE(run.contains("error"),(std::string(ii::json::serialize(run))).c_str());CTEST_CHECK(cleared["structuredContent"].object()["complete"].flag());
        CTEST_COMPARE(run["error"].object()["data"].object()["error_code"],"cancelled");
        const auto id=cleared["structuredContent"].object()["session_id"].text();CTEST_CHECK(engine->session(id).messages.empty());
        CTEST_COMPARE(starts,(std::vector<std::string>{"startup","clear"}));
        CTEST_CHECK(call(second,3,"iiLocalLLM.agent.clear",{{"session_id",id}})["isError"].flag());
        CTEST_COMPARE(call(first,4,"iiLocalLLM.agent.run",{{"prompt","fresh"}})["structuredContent"].object()["text"],"fresh");
        first.close();second.close();
    }
    void sessionEndFollowsConversationReplacementAndConnectionClose() {
        agent_ctest::Workspace root;const auto workspace=root.join("workspace");iiFileProvider::fsio::ensureDirectory(workspace);
        auto model=std::make_shared<HistoryModel>();auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("sessions");eo.compaction.automatic=false;
        ii::json::Array ended;eo.hooks.push_back([&](const a::HookInput& input,const CancellationToken&){
            if(input.kind==a::HookKind::SessionEnd)ended.push_back(ii::json::Object{{"id",input.sessionId},{"reason",input.context["reason"]}});
            return a::HookResult{};});
        auto engine=std::make_shared<a::Engine>(model,registry,policy,eo);a::McpServerOptions options;options.workingDirectory=workspace;options.engine=engine;options.model="local";
        auto bridge=a::mcpServerOptions(registry,policy,options);m::ServerSession first(bridge),second(bridge);initialize(first);initialize(second);
        const auto old=call(first,2,"iiLocalLLM.agent.run",{{"prompt","one"}})["structuredContent"].object().field("session_id");
        const auto other=call(second,2,"iiLocalLLM.agent.run",{{"prompt","two"}})["structuredContent"].object().field("session_id");
        CTEST_CHECK(ended.empty());const auto fresh=call(first,3,"iiLocalLLM.agent.run",{{"prompt","fresh"},{"new_session",true}})["structuredContent"].object().field("session_id");
        CTEST_CHECK(old!=fresh);CTEST_COMPARE(ended.size(),1);CTEST_COMPARE(ended.front().object()["id"],old);CTEST_COMPARE(ended.front().object()["reason"],"clear");
        first.close();CTEST_COMPARE(ended.size(),2);CTEST_COMPARE(ended.back().object()["id"],fresh);CTEST_COMPARE(ended.back().object()["reason"],"other");
        first.close();CTEST_COMPARE(ended.size(),2);second.close();CTEST_COMPARE(ended.size(),3);CTEST_COMPARE(ended.back().object()["id"],other);
        engine->close();CTEST_COMPARE(ended.size(),3);CTEST_CHECK(!engine->session(old.text()).messages.empty());
    }
    void permissionInspectionAndFileReloadUseHostWorkspace() {
        agent_ctest::Workspace root;const auto workspace=root.join("workspace");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(workspace+"/.claude"));
        const auto path=workspace+"/.claude/settings.json";
        auto save=[&](const char* behavior) { iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(file,filePathForIO))throw std::runtime_error("fixture");agent_files::write(file,ii::json::serialize(ii::json::Object{{"permissions",ii::json::Object{{behavior,ii::json::Array{"Write(/output/**)"}}}}})); };
        save("allow");a::PermissionSettingsOptions settings;settings.workingDirectory=workspace;settings.fallbackMode=a::PermissionMode::DontAsk;
        auto policy=std::make_shared<a::SettingsPermissionPolicy>(settings);auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,workspace);
        a::McpServerOptions options;options.workingDirectory=workspace;
        m::ServerSession session(a::mcpServerOptions(registry,policy,options));initialize(session);
        auto result=call(session,2,"iiLocalLLM.agent.permissions.get");CTEST_COMPARE(result["structuredContent"].object()["provider"],"settings");
        const auto written=call(session,3,"Write",{{"path","output/first"},{"content","first"}});
        CTEST_CHECK_MESSAGE(!written["isError"].flag(),(std::string(ii::json::serialize(written))).c_str());
        CTEST_CHECK(agent_ctest::exists(workspace+"/output/first"));save("deny");
        CTEST_CHECK(call(session,4,"Write",{{"path","output/second"},{"content","second"}})["isError"].flag());CTEST_CHECK(!agent_ctest::exists(workspace+"/output/second"));
        CTEST_CHECK(call(session,5,"iiLocalLLM.agent.permissions.get",{{"working_directory",root.path()}})["isError"].flag());
    }
    void subagentConnectionsAreIsolatedAndClosedChildrenStop() {
        agent_ctest::Workspace root; const auto workspace=root.join("workspace");iiFileProvider::fsio::ensureDirectory(workspace);
        auto model=std::make_shared<HistoryModel>();auto registry=std::make_shared<a::ToolRegistry>();
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("sessions");eo.compaction.automatic=false;
        a::SubagentOptions so;so.workingDirectory=workspace;so.stateDirectory=root.join("subagents");
        so.profiles.enabled=true;so.profiles.projectBoundary=workspace;
        auto agents=std::make_shared<a::Subagents>(model,registry,policy,eo,so);a::Subagents::attach(eo,agents);
        auto engine=std::make_shared<a::Engine>(model,registry,policy,eo);
        a::McpServerOptions options;options.workingDirectory=workspace;options.engine=engine;options.model="local";
        auto bridge=a::mcpServerOptions(registry,policy,options);
        m::ServerSession first(bridge),second(bridge);initialize(first);initialize(second);
        auto profiles=call(first,20,"iiLocalLLM.agent.agents.profiles");
        CTEST_COMPARE(profiles["structuredContent"].object()["profiles"].array().size(),3);
        CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(workspace+"/.claude/agents"));iiFileProvider::native::Device profile(false); const auto profilePathForIO=iiFileProvider::fsio::path(workspace+"/.claude/agents/check.md");CTEST_CHECK(agent_files::openWrite(profile,profilePathForIO));agent_files::write(profile,"---\nname: custom\ndescription: MCP profile\n---\nInspect data.\n");profile.close();
        profiles=call(first,21,"iiLocalLLM.agent.agents.profiles");CTEST_COMPARE(profiles["structuredContent"].object()["profiles"].array().size(),4);
        const auto custom=call(first,22,"iiLocalLLM.agent.agents.run",{{"prompt","MCP_PROFILE"},{"subagent_type","custom"}});CTEST_CHECK(!custom["isError"].flag());
        auto launched=call(first,2,"iiLocalLLM.agent.agents.run",{{"prompt","hold"},{"run_in_background",true}});
        CTEST_CHECK(!launched["isError"].flag());const auto id=launched["structuredContent"].object().field("agentId");
        CTEST_WAIT_DEFAULT(model->waiting.load());
        auto foreign=call(second,2,"iiLocalLLM.agent.agents.output",{{"agent_id",id}});CTEST_CHECK(foreign["isError"].flag());
        auto listed=call(first,3,"iiLocalLLM.agent.agents.list");
        ii::json::Object state;for(const auto& value:listed["structuredContent"].object()["agents"].array())if(value.object()["agentId"]==id)state=value.object();
        CTEST_CHECK(!state.empty());
        CTEST_CHECK(agent_ctest::moveFolder(workspace+"/.claude/agents",workspace+"/.claude/saved-agents"));
        CTEST_CHECK(createNativeTestLink(root.path(),workspace+"/.claude/agents"));
        CTEST_CHECK(call(first,23,"iiLocalLLM.agent.agents.profiles")["isError"].flag());
        CTEST_CHECK(!call(first,24,"iiLocalLLM.agent.agents.output",{{"agent_id",id}})["isError"].flag());
        // Use the connection's actual parent identity instead of depending on UUID sort order.
        const auto metadata=call(first,4,"iiLocalLLM.agent.session")["structuredContent"].object();
        const auto owner=metadata["session_id"].text();
        first.close();CTEST_COMPARE(agents->output(owner,id.text(),true,2000)["status"],"cancelled");
        auto other=call(second,3,"iiLocalLLM.agent.agents.list");CTEST_CHECK(other["structuredContent"].object()["agents"].array().empty());
        CTEST_COMPARE(state["agentId"],id);
    }
    void builtinIsoSkillUsesTheConnectionConversation() {
        agent_ctest::Workspace root;
        auto registry = std::make_shared<a::ToolRegistry>();
        auto deniedPolicy = std::make_shared<a::RulePolicy>();
        a::EngineOptions options{.decision={.enabled=false}};
        options.sessionsDirectory = root.join("denied-sessions"); options.webFetchEnabled = true;
        auto deniedEngine = std::make_shared<a::Engine>(std::make_shared<HistoryModel>(), registry, deniedPolicy, options);
        a::McpServerOptions deniedConfig; deniedConfig.workingDirectory = root.path(); deniedConfig.engine = deniedEngine; deniedConfig.model = "fixture";
        m::ServerSession denied(a::mcpServerOptions(registry, deniedPolicy, deniedConfig)); initialize(denied);
        CTEST_CHECK(call(denied, 2, "iiLocalLLM.agent.run", {{"skill", "find-iso"}, {"skill_arguments", "Windows x64"}})["isError"].flag());
        denied.close(); deniedEngine->close();
        auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Default,
            std::vector<a::PermissionRule>{{"iiLocalLLM.agent.run", a::PermissionBehavior::Allow}});
        options.sessionsDirectory = root.join("allowed-sessions");
        auto engine = std::make_shared<a::Engine>(std::make_shared<HistoryModel>(), registry, policy, options);
        a::McpServerOptions config; config.workingDirectory = root.path(); config.engine = engine; config.model = "fixture";
        m::ServerSession connection(a::mcpServerOptions(registry, policy, config)); initialize(connection);
        const auto items = call(connection, 2, "iiLocalLLM.agent.skills.list")["structuredContent"].object()["skills"].array();
        CTEST_COMPARE(items.size(), 1); CTEST_COMPARE(items[0].object()["name"], "find-iso");
        const auto run = call(connection, 3, "iiLocalLLM.agent.run", {{"skill", "find-iso"}, {"skill_arguments", "Windows x64"}});
        CTEST_CHECK_MESSAGE(!run["isError"].flag(), (ii::json::serialize(run)).c_str());
        CTEST_CHECK(run["structuredContent"].object()["text"].text().contains("Windows x64"));
    }
    void skillCatalogAndInvocationUseTheConnectionConversation() {
        for(bool fork:{false,true}) {
        agent_ctest::Workspace root; const auto path = root.join(".claude/skills/inspect"); CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(path));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path + "/SKILL.md"); CTEST_CHECK(agent_files::openWrite(file,filePathForIO));
        agent_files::write(file,std::string("---\ndescription: Inspect\ndisable-model-invocation: true\n")+(fork?"context: fork\n":"")+"---\nMCP_SKILL $ARGUMENTS"); file.close();
        auto registry = std::make_shared<a::ToolRegistry>(); auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions eo{.decision={.enabled=false}}; eo.sessionsDirectory = root.join("sessions");
        auto model=std::make_shared<HistoryModel>();std::shared_ptr<a::Subagents> agents;agent_ctest::Workspace children;
        if(fork) {
            a::SubagentOptions so;so.workingDirectory=root.path();so.stateDirectory=children.join("state");
            agents=std::make_shared<a::Subagents>(model,registry,policy,eo,so);a::Subagents::attach(eo,agents);
        }
        auto engine = std::make_shared<a::Engine>(model, registry, policy, eo);
        a::McpServerOptions config; config.workingDirectory = root.path(); config.engine = engine; config.model = "fixture";
        const auto options = a::mcpServerOptions(registry, policy, config);
        m::ServerSession first(options), second(options); initialize(first); initialize(second);
        CTEST_COMPARE(call(first, 2, "iiLocalLLM.agent.skills.list")["structuredContent"].object()["skills"].array().size(), 1);
        const auto value = call(first, 3, "iiLocalLLM.agent.run", {{"skill", "inspect"}, {"skill_arguments", "private args"}});
        CTEST_CHECK_MESSAGE(!value["isError"].flag(), (ii::json::serialize(value)).c_str());
        CTEST_CHECK(value["structuredContent"].object()["text"].text().contains("MCP_SKILL private args"));
        const auto other = call(second, 2, "iiLocalLLM.agent.run", {{"prompt", "other"}});
        CTEST_CHECK(!other["structuredContent"].object()["text"].text().contains("private args"));
        CTEST_CHECK(call(first, 4, "iiLocalLLM.agent.run", {{"skill", "missing"}})["isError"].flag());
        CTEST_CHECK(call(first, 5, "iiLocalLLM.agent.inputs.run", {{"skill", "inspect"}})["isError"].flag());
        if(fork) {
            const auto state=call(first,6,"iiLocalLLM.agent.session",{{"include_messages",true}})["structuredContent"].object();
            CTEST_COMPARE(state["messages"].array().size(),2);
            const auto jobs=call(first,7,"iiLocalLLM.agent.agents.list")["structuredContent"].object()["agents"].array();CTEST_COMPARE(jobs.size(),1);
        }
        }
    }
    void urgentInputBypassesTheRunningConversationLock() {
        agent_ctest::Workspace root; auto registry = std::make_shared<a::ToolRegistry>();
        auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass); auto model = std::make_shared<HistoryModel>();
        a::EngineOptions eo{.decision={.enabled=false}}; eo.sessionsDirectory = root.join("sessions");
        auto engine = std::make_shared<a::Engine>(model, registry, policy, eo);
        a::McpServerOptions config; config.workingDirectory = root.path(); config.engine = engine; config.model = "fixture";
        const auto options = a::mcpServerOptions(registry, policy, config);
        m::ServerSession first(options), second(options); initialize(first); initialize(second);
        first.receive(request(10, "tools/call", {{"name", "iiLocalLLM.agent.run"}, {"arguments", ii::json::Object{{"prompt", "hold"}}}}));
        CTEST_WAIT_VERIFY(model->waiting.load(), 2000);
        first.receive(request(11, "tools/call", {{"name", "iiLocalLLM.agent.inputs.enqueue"},
            {"arguments", ii::json::Object{{"text", "follow-up"}, {"priority", "now"}}}}));
        ii::json::Object queued, done; auto clock=std::chrono::steady_clock::now(); clock=std::chrono::steady_clock::now();
        while ((queued.empty() || done.empty()) && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-clock).count() < 3000) for (const auto& value : first.takeMessages(20)) {
            const auto message = value.object();
            if (message["id"].int32() == 11) queued = message;
            if (message["id"].int32() == 10) done = message;
        }
        CTEST_CHECK_MESSAGE(!queued.empty() && !queued.contains("error") && !queued["result"].object()["isError"].flag(), "Input must reach a running MCP agent");
        CTEST_CHECK_MESSAGE(!done.empty(), "Urgent input must interrupt the current model call");
        CTEST_CHECK(done["result"].object()["structuredContent"].object()["text"].text().ends_with("follow-up"));
        const auto saved = call(first, 12, "iiLocalLLM.agent.inputs.enqueue", {{"text", "first connection only"}});
        CTEST_CHECK(!saved["isError"].flag());
        CTEST_COMPARE(call(second, 2, "iiLocalLLM.agent.inputs.list")["structuredContent"].object()["count"].int32(), 0);
        CTEST_CHECK(!call(first, 13, "iiLocalLLM.agent.inputs.run")["isError"].flag());
        CTEST_COMPARE(call(first, 14, "iiLocalLLM.agent.inputs.list")["structuredContent"].object()["count"].int32(), 0);
    }
    void newConversationPreservesPreviousBackgroundShells() {
#if (!(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)) || TARGET_OS_IPHONE || defined(__ANDROID__)
        agent_ctest::skip("Background shell execution requires a desktop host");
#endif
        agent_ctest::Workspace root; auto registry = std::make_shared<a::ToolRegistry>();
        auto shells = std::make_shared<a::ShellTasks>(root.path(), root.join("shells"));
        a::registerWorkspaceTools(*registry, root.path(), shells);
        auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions eo{.decision={.enabled=false}}; eo.sessionsDirectory = root.join("sessions");
        auto engine = std::make_shared<a::Engine>(std::make_shared<HistoryModel>(), registry, policy, eo);
        a::McpServerOptions config; config.workingDirectory = root.path(); config.engine = engine; config.model = "fixture";
        m::ServerSession session(a::mcpServerOptions(registry, policy, config)); initialize(session);
        const auto started = call(session, 2, "Bash", {{"command", "sleep 30"}, {"run_in_background", true}});
        const auto taskId = started["structuredContent"].object()["backgroundTaskId"].text(); CTEST_CHECK(!taskId.empty());
        const auto original = call(session, 3, "iiLocalLLM.agent.session")["structuredContent"].object()["session_id"].text();
        const auto reset = call(session, 4, "iiLocalLLM.agent.run", {{"prompt", "New session"}, {"new_session", true}});
        CTEST_CHECK(!reset["isError"].flag());
        const auto fresh=reset["structuredContent"].object()["session_id"].text();
        CTEST_CHECK(reset["structuredContent"].object()["clear"].object()["complete"].flag());
        CTEST_THROWS(Error,shells->output(original,taskId,false));
        CTEST_COMPARE(call(session, 5, "ShellTaskList")["structuredContent"].object()["tasks"].array().size(),1);
        CTEST_CHECK(!call(session, 6, "TaskOutput", {{"task_id", taskId}, {"block", false}})["isError"].flag());
        session.close();CTEST_COMPARE(shells->output(fresh,taskId,false)["task"].object()["status"],"killed");
    }
    void shellControlsShareAgentIdentityAndInterruptDuringRun() {
#if (!(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)) || TARGET_OS_IPHONE || defined(__ANDROID__)
        agent_ctest::skip("Background shell execution requires a desktop host");
#endif
        agent_ctest::Workspace root; auto registry = std::make_shared<a::ToolRegistry>();
        auto shells = std::make_shared<a::ShellTasks>(root.path(), root.join("shells"));
        a::registerWorkspaceTools(*registry, root.path(), shells);
        auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass); auto model = std::make_shared<HistoryModel>();
        a::EngineOptions eo{.decision={.enabled=false}}; eo.sessionsDirectory = root.join("sessions");
        auto engine = std::make_shared<a::Engine>(model, registry, policy, eo);
        a::McpServerOptions config; config.workingDirectory = root.path(); config.engine = engine; config.model = "fixture";
        const auto options = a::mcpServerOptions(registry, policy, config);
        m::ServerSession first(options), second(options); initialize(first); initialize(second);
        const auto started = call(first, 2, "Bash", {{"command", "printf mcp-job; sleep 30"}, {"run_in_background", true}});
        CTEST_CHECK(!started["isError"].flag()); const auto taskId = started["structuredContent"].object().field("backgroundTaskId");
        CTEST_CHECK(!taskId.text().empty());
        const auto sessionId = call(first, 3, "iiLocalLLM.agent.session")["structuredContent"].object()["session_id"].text();
        CTEST_CHECK(!sessionId.empty());
        CTEST_COMPARE(engine->runShellTool(sessionId, "ShellTaskList").data["tasks"].array().size(), 1);
        CTEST_CHECK(call(second, 2, "TaskOutput", {{"task_id", taskId}, {"block", false}})["isError"].flag());
        first.receive(request(10, "tools/call", {{"name", "iiLocalLLM.agent.run"}, {"arguments", ii::json::Object{{"prompt", "hold"}}}}));
        CTEST_WAIT_VERIFY(model->waiting.load(), 2000);
        first.receive(request(11, "tools/call", {{"name", "TaskOutput"}, {"arguments", ii::json::Object{{"task_id", taskId}, {"timeout", 30000}}}}));
        first.receive(request(12, "tools/call", {{"name", "TaskStop"}, {"arguments", ii::json::Object{{"task_id", taskId}}}}));
        ii::json::Object stop, output; auto clock=std::chrono::steady_clock::now(); clock=std::chrono::steady_clock::now();
        while ((stop.empty() || output.empty()) && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-clock).count() < 2000) for (const auto& value : first.takeMessages(20)) {
            const auto message = value.object();
            if (message["id"].int32() == 12) stop = message["result"].object();
            if (message["id"].int32() == 11) output = message["result"].object();
        }
        model->released = true;
        CTEST_CHECK_MESSAGE(!stop.empty() && !stop["isError"].flag(), "TaskStop must run while the model and TaskOutput are waiting");
        CTEST_COMPARE(output["structuredContent"].object()["task"].object()["status"], "killed");
        const auto remaining = engine->runShellTool(sessionId, "Bash", {{"command", "sleep 30"}, {"run_in_background", true}}).data["backgroundTaskId"].text();
        first.close(); second.close();
        CTEST_COMPARE(shells->output(sessionId, remaining, false, 0, 0, 1024)["task"].object()["status"], "killed");
    }
    void taskToolsAreConnectionBoundAndShareAgentState() {
        agent_ctest::Workspace root; auto registry = std::make_shared<a::ToolRegistry>();
        auto policy = std::make_shared<a::RulePolicy>();
        a::McpServerOptions config; config.workingDirectory = root.path();
        config.taskStore = std::make_shared<a::TaskStore>(root.join("standalone"));
        auto serverOptions = a::mcpServerOptions(registry, policy, config);
        m::ServerSession first(serverOptions), second(serverOptions); initialize(first); initialize(second);
        auto created = call(first, 2, "TaskCreate", {{"subject", "Verify"}, {"description", "Run checks"}});
        CTEST_CHECK(!created["isError"].flag()); CTEST_COMPARE(created["structuredContent"].object()["task"].object()["id"], "1");
        CTEST_COMPARE(call(first, 3, "TaskList")["structuredContent"].object()["tasks"].array().size(), 1);
        CTEST_CHECK(call(second, 2, "TaskList")["structuredContent"].object()["tasks"].array().empty());
        CTEST_CHECK(call(second, 3, "TaskList", {{"listId", "first"}})["isError"].flag());
        first.close();
        m::ServerSession replacement(serverOptions); initialize(replacement);
        CTEST_CHECK(call(replacement, 2, "TaskList")["structuredContent"].object()["tasks"].array().empty());

        a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions"); options.taskToolsEnabled = true;
        auto enginePolicy = std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        config.taskStore.reset(); config.engine = std::make_shared<a::Engine>(std::make_shared<HistoryModel>(), registry, enginePolicy, options);
        config.model = "fixture";
        m::ServerSession agent(a::mcpServerOptions(registry, enginePolicy, config)); initialize(agent);
        CTEST_CHECK(!call(agent, 2, "TaskCreate", {{"subject", "Persisted"}, {"description", "Inspect actual state"}})["isError"].flag());
        const auto id = call(agent, 3, "iiLocalLLM.agent.session")["structuredContent"].object()["session_id"].text();
        CTEST_COMPARE(config.engine->runTaskTool(id, "TaskList").data["total"].int32(), 1);
        const auto reply = call(agent, 4, "iiLocalLLM.agent.run", {{"prompt", "Inspect tasks"}});
        CTEST_CHECK(reply["structuredContent"].object()["text"].text().contains("Persisted"));
        call(agent, 5, "iiLocalLLM.agent.run", {{"prompt", "New work"}, {"new_session", true}});
        CTEST_CHECK(call(agent, 6, "TaskList")["structuredContent"].object()["tasks"].array().empty());
        CTEST_COMPARE(config.engine->runTaskTool(id, "TaskList").data["total"].int32(), 1);
    }
    void lifecycleAndValidation() {
        m::ServerSession s(options());
        s.receive(request(9, "tools/list")); CTEST_COMPARE(next(s)["error"].object()["code"].int32(), -32002);
        initialize(s); CTEST_CHECK(s.isInitialized()); CTEST_COMPARE(s.clientInfo()["name"].text(), "test-client");
        s.receive(request(2, "tools/list")); CTEST_COMPARE(next(s)["result"].object()["tools"].array().size(), 1);
        s.receive(request(3, "unknown")); CTEST_COMPARE(next(s)["error"].object()["code"].int32(), -32601);
        auto invalid = request(4, "tools/call"); invalid["params"] = ii::json::Array{};
        s.receive(invalid); CTEST_COMPARE(next(s)["error"].object()["code"].int32(), -32602);
        s.receive(request(5, "initialize")); CTEST_COMPARE(next(s)["error"].object()["code"].int32(), -32600);
    }
    void progressAndStructuredResult() {
        m::ServerSession s(options()); initialize(s);
        s.receive(request(2, "tools/call", {{"name", "echo"}, {"arguments", ii::json::Object{{"text", "한글 값"}}},
            {"_meta", ii::json::Object{{"progressToken", "caller-token"}}}}));
        std::vector<ii::json::Item> messages;
        auto timer=std::chrono::steady_clock::now(); timer=std::chrono::steady_clock::now();
        while (messages.size() < 3 && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-timer).count() < 5000) messages.append_range(s.takeMessages(200));
        CTEST_COMPARE(messages.size(), 3);
        CTEST_COMPARE(messages[0].object()["params"].object()["progressToken"].text(), "caller-token");
        CTEST_COMPARE(messages[1].object()["params"].object()["progress"].int32(), 2);
        CTEST_COMPARE(messages[2].object()["result"].object()["structuredContent"].object()["text"].text(), "한글 값");
        CTEST_COMPARE(messages[2].object()["result"].object()["_meta"].object()["app"].text(), "fixture");
    }
    void boundedRequestsAndCancellation() {
        auto o = options(); o.maxConcurrentRequests = 1; o.maxQueuedRequests = 0;
        std::atomic_bool started = false, stopped = false;
        o.handlers["test/wait"] = [&](const auto&, const m::ServerRequestContext& c) {
            started = true;
            while (!c.cancellation.isCancelled()) std::this_thread::sleep_for(1ms);
            stopped = true; c.cancellation.throwIfCancelled(); return ii::json::Object{};
        };
        m::ServerSession s(o); initialize(s);
        s.receive(request(2, "test/wait")); CTEST_WAIT_DEFAULT(started.load());
        s.receive(request(3, "test/wait")); CTEST_COMPARE(next(s)["error"].object()["code"].int32(), -32000);
        s.receive({{"jsonrpc", "2.0"}, {"method", "notifications/cancelled"}, {"params", ii::json::Object{{"requestId", 2}}}});
        CTEST_WAIT_DEFAULT(stopped.load());
        s.receive(request(4, "ping")); CTEST_COMPARE(next(s)["id"].int32(), 4);
        CTEST_CHECK(s.takeMessages().empty());
    }
    void snapshotsAndSessionIsolation() {
        auto o = options(); o.listPageSize = 1;
        ii::json::Array definitions{tool("one"), tool("two"), tool("three")};
        o.lists["tools/list"] = [&](const auto&) { return definitions; };
        m::ServerSession a(o), b(o); initialize(a); initialize(b);
        CTEST_CHECK(a.id() != b.id());
        a.receive(request(2, "tools/list")); auto first = next(a)["result"].object();
        const auto cursor = first["nextCursor"].text(); CTEST_CHECK(!cursor.empty());
        definitions = {tool("replacement")};
        b.receive(request(2, "tools/list", {{"cursor", cursor}})); CTEST_COMPARE(next(b)["error"].object()["code"].int32(), -32602);
        a.receive(request(3, "tools/list", {{"cursor", cursor}})); auto second = next(a)["result"].object();
        CTEST_COMPARE(second["tools"].array()[0].object()["name"].text(), "two");
        a.receive(request(4, "tools/list", {{"cursor", second["nextCursor"]}}));
        const auto last = next(a)["result"].object(); CTEST_CHECK(!last.contains("nextCursor"));
        CTEST_COMPARE(last["tools"].array()[0].object()["name"].text(), "three");
    }
    void reverseRequestAndTimeout() {
        auto o = options();
        o.handlers["test/roots"] = [](const auto&, const m::ServerRequestContext& c) { return c.requestClient("roots/list", {}, 1000); };
        o.handlers["test/timeout"] = [](const auto&, const m::ServerRequestContext& c) { return c.requestClient("roots/list", {}, 30); };
        m::ServerSession s(o); initialize(s, {{"roots", ii::json::Object{}}});
        s.receive(request(2, "test/roots")); const auto reverse = next(s);
        CTEST_COMPARE(reverse["method"].text(), "roots/list");
        s.receive({{"jsonrpc", "2.0"}, {"id", reverse["id"]}, {"result", ii::json::Object{{"roots", ii::json::Array{}}}}});
        CTEST_COMPARE(next(s)["id"].int32(), 2);
        s.receive(request(3, "test/timeout")); const auto pending = next(s); CTEST_CHECK(pending.contains("method"));
        std::vector<ii::json::Item> messages;
        auto timer=std::chrono::steady_clock::now(); timer=std::chrono::steady_clock::now();
        while (messages.size() < 2 && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-timer).count() < 5000) messages.append_range(s.takeMessages(200));
        CTEST_COMPARE(messages.size(), 2);
        CTEST_COMPARE(messages[0].object()["method"].text(), "notifications/cancelled");
        CTEST_COMPARE(messages[1].object()["id"].int32(), 3); CTEST_CHECK(messages[1].object().contains("error"));
    }
    void legacyBatchAndModernRejection() {
        m::ServerSession legacy(options()); initialize(legacy, {}, "2025-03-26");
        legacy.receiveBatch({request(2, "tools/list"), request(3, "ping"), 42,
            ii::json::Object{{"jsonrpc", "2.0"}, {"method", "notifications/example"}}});
        const auto messages = legacy.takeMessages(2000); CTEST_COMPARE(messages.size(), 1); CTEST_CHECK(messages[0].is_array());
        const auto replies = messages[0].array(); CTEST_COMPARE(replies.size(), 3);
        std::set<int> ids; for (const auto& value : replies) if (!value.object()["id"].null()) ids.insert(value.object()["id"].int32());
        CTEST_COMPARE(ids, (std::set<int>{2, 3})); CTEST_COMPARE(legacy.takeNotifications().size(), 1);
        m::ServerSession modern(options()); initialize(modern);
        modern.receiveBatch({request(2, "ping")}); CTEST_COMPARE(next(modern)["error"].object()["code"].int32(), -32600);
        modern.receive(request(3, "ping")); CTEST_COMPARE(next(modern)["id"].int32(), 3);
    }
    void oversizedLegacyResponseKeepsBatchMembership() {
        auto o = options(); o.maxMessageBytes = 1024; o.maxQueuedBytes = 4096;
        o.handlers["test/large"] = [](const auto&, const auto&) {
            return ii::json::Object{{"text", std::string(2048, 'x')}};
        };
        m::ServerSession s(o); initialize(s, {}, "2025-03-26");
        s.receiveBatch({request(2, "test/large"), request(3, "ping")});
        const auto frames = s.takeMessages(2000);
        CTEST_COMPARE(frames.size(), 1); CTEST_CHECK(frames[0].is_array());
        const auto replies = frames[0].array(); CTEST_COMPARE(replies.size(), 2);
        std::set<int> ids;
        for (const auto& value : replies) {
            const auto response = value.object(); ids.insert(response["id"].int32());
            if (response["id"] == 2) CTEST_COMPARE(response["error"].object()["code"].int32(), -32000);
            else CTEST_CHECK(response.contains("result"));
        }
        CTEST_COMPARE(ids, (std::set<int>{2, 3}));
        s.receive(request(4, "ping")); CTEST_COMPARE(next(s)["id"].int32(), 4);
    }
    void exportedToolsKeepPolicyAndContent() {
        agent_ctest::Workspace root;
        auto registry = std::make_shared<a::ToolRegistry>();
        a::Tool value; value.definition = {"value", "Read a value", {{"type", "object"}, {"additionalProperties", false}}, {}, true, true};
        value.execute = [](const auto&, const auto&) { return a::ToolResult{"hello", {{"number", 7}}, false,
            {ii::json::Object{{"type", "image"}, {"data", "eA=="}, {"mimeType", "image/png"}}}, {{"private", "payload"}}}; };
        registry->add(value);
        a::Tool denied = value; denied.definition.name = "write"; denied.definition.readOnly = false; registry->add(denied);
        a::McpServerOptions config; config.workingDirectory = root.path(); config.appId = "com.iisacc.fixture";
        m::ServerSession s(a::mcpServerOptions(registry, std::make_shared<a::RulePolicy>(), config)); initialize(s);
        const auto result = call(s, 2, "value");
        CTEST_COMPARE(result["structuredContent"].object()["number"].int32(), 7);
        CTEST_COMPARE(result["_meta"].object()["private"].text(), "payload");
        const auto content = result["content"].array();
        CTEST_COMPARE(content[0].object()["type"].text(), "text");
        CTEST_COMPARE(content[1].object()["type"].text(), "image");
        CTEST_COMPARE(content.size(), 3);
        CTEST_COMPARE(ii::json::read_document(content.back().object()["text"].text()).value_or(ii::json::Item{}).object(),
            result["structuredContent"].object());
        CTEST_CHECK(call(s, 3, "write")["isError"].flag());
        CTEST_CHECK(call(s, 4, "value", {{"extra", true}})["isError"].flag());
        s.receive(request(5, "tools/call", {{"name", "missing"}})); CTEST_COMPARE(next(s)["error"].object()["code"].int32(), -32602);
    }
    void structuredOutputTextIsNotDuplicated() {
        agent_ctest::Workspace root;
        for (const auto& json : std::vector<std::string>{"{\"value\":7}", "{\n  \"value\": 7\n}"}) {
            for (const auto& version : std::vector<std::string>{"2025-11-25", "2025-03-26"}) {
                auto registry = std::make_shared<a::ToolRegistry>();
                a::Tool value; value.definition = {"value", "Read a value", {{"type", "object"}}, {}, true, true};
                value.execute = [json](const auto&, const auto&) { return a::ToolResult{json, {{"value", 7}}}; };
                registry->add(value);
                a::McpServerOptions config; config.workingDirectory = root.path();
                m::ServerSession session(a::mcpServerOptions(registry, std::make_shared<a::RulePolicy>(), config)); initialize(session, {}, version);
                CTEST_COMPARE(call(session, 2, "value")["content"].array().size(), 1);
            }
        }
    }
    void manualCompactionIsConnectionBound() {
        agent_ctest::Workspace root; auto registry = std::make_shared<a::ToolRegistry>();
        a::EngineOptions engineConfig{.decision={.enabled=false}}; engineConfig.sessionsDirectory = root.join("sessions");
        auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        auto engine = std::make_shared<a::Engine>(std::make_shared<HistoryModel>(), registry, policy, engineConfig);
        a::McpServerOptions config; config.workingDirectory = root.path(); config.engine = engine; config.model = "fixture";
        const auto serverOptions = a::mcpServerOptions(registry, policy, config);
        m::ServerSession first(serverOptions), second(serverOptions); initialize(first); initialize(second);
        call(first, 2, "iiLocalLLM.agent.run", {{"prompt", std::string(1000, 'a')}});
        call(first, 3, "iiLocalLLM.agent.run", {{"prompt", std::string(1000, 'b')}});
        call(first, 4, "iiLocalLLM.agent.run", {{"prompt", "Continue the task"}});
        const auto compacted = call(first, 5, "iiLocalLLM.agent.compact", {{"instructions", "Preserve unfinished work"}});
        CTEST_CHECK(!compacted.field("isError").flag());
        CTEST_COMPARE(compacted.field("structuredContent").object().field("usage").object().field("compactions").int32(), 1);
        const auto state = call(first, 6, "iiLocalLLM.agent.session").field("structuredContent").object();
        CTEST_COMPARE(state.field("message_count").int32(), 6); CTEST_COMPARE(state.field("compaction_count").int32(), 1);
        CTEST_CHECK(call(second, 2, "iiLocalLLM.agent.compact").field("isError").flag());
        CTEST_CHECK(call(second, 3, "iiLocalLLM.agent.compact", {{"session_id", state.field("session_id")}}).field("isError").flag());
    }
    void localAgentConversationsAreIsolated() {
        agent_ctest::Workspace root;
        auto registry = std::make_shared<a::ToolRegistry>();
        a::EngineOptions engineConfig{.decision={.enabled=false}}; engineConfig.sessionsDirectory = root.join("sessions");
        auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        auto engine = std::make_shared<a::Engine>(std::make_shared<HistoryModel>(), registry, policy, engineConfig);
        a::McpServerOptions config; config.workingDirectory = root.path(); config.engine = engine; config.model = "fixture";
        const auto serverOptions = a::mcpServerOptions(registry, policy, config);
        m::ServerSession first(serverOptions), second(serverOptions); initialize(first); initialize(second);
        const auto one = call(first, 2, "iiLocalLLM.agent.run", {{"prompt", "private-first"}});
        const auto two = call(second, 2, "iiLocalLLM.agent.run", {{"prompt", "private-second"}});
        const auto resumed = call(first, 3, "iiLocalLLM.agent.run", {{"prompt", "follow-up"}});
        CTEST_CHECK(one["structuredContent"].object()["session_id"] != two["structuredContent"].object()["session_id"]);
        CTEST_COMPARE(two["structuredContent"].object()["text"].text(), "private-second");
        CTEST_COMPARE(resumed["structuredContent"].object()["text"].text(), "private-first|follow-up");
        CTEST_CHECK(call(second, 3, "iiLocalLLM.agent.session", {{"session_id", one["structuredContent"].object()["session_id"]}})["isError"].flag());
        const auto reset = call(first, 4, "iiLocalLLM.agent.run", {{"prompt", "new"}, {"new_session", true}});
        CTEST_COMPARE(reset["structuredContent"].object()["text"].text(), "new");
        CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(root.join("src")));
        iiFileProvider::native::Device rules(false); const auto rulesPathForIO=iiFileProvider::fsio::path(root.join("src/AGENTS.md")); CTEST_CHECK(agent_files::openWrite(rules,rulesPathForIO));
        agent_files::write(rules,"Scoped MCP instructions"); rules.close();
        const auto scoped = call(first, 5, "iiLocalLLM.agent.run", {{"prompt", "scoped"}, {"context_paths", ii::json::Array{"src/new.cpp"}}});
        CTEST_CHECK(scoped["structuredContent"].object()["text"].text().contains("Scoped MCP instructions"));
        const auto unrelated = call(second, 4, "iiLocalLLM.agent.run", {{"prompt", "unchanged"}});
        CTEST_CHECK(!unrelated["structuredContent"].object()["text"].text().contains("Scoped MCP instructions"));
        CTEST_CHECK(call(first, 6, "iiLocalLLM.agent.run", {{"prompt", "invalid"}, {"context_paths", ii::json::Array{"../outside"}}})["isError"].flag());
    }
    void resourcesPromptsSubscriptionsAndLegacyContent() {
        auto o = options();
        o.lists["resources/list"] = [](const auto&) { return ii::json::Array{ii::json::Object{{"uri", "fixture://value"}, {"name", "value"}}}; };
        o.lists["resources/templates/list"] = [](const auto&) { return ii::json::Array{ii::json::Object{{"uriTemplate", "fixture://{key}"}, {"name", "template"}}}; };
        o.handlers["resources/read"] = [](const auto& p, const auto&) { return ii::json::Object{{"contents", ii::json::Array{ii::json::Object{{"uri", p["uri"]}, {"text", "resource text"}}}}}; };
        o.handlers["resources/subscribe"] = [](const auto& p, const auto&) { if (p["uri"] != "fixture://value") throw m::RpcError(-32602, "Unknown resource"); return ii::json::Object{}; };
        o.lists["prompts/list"] = [](const auto&) { return ii::json::Array{ii::json::Object{{"name", "summary"}}}; };
        o.handlers["prompts/get"] = [](const auto&, const auto&) { return ii::json::Object{{"messages", ii::json::Array{ii::json::Object{{"role", "user"},
            {"content", ii::json::Object{{"type", "text"}, {"text", "Summarize this"}}}}}}}; };
        m::ServerSession first(o), second(o); initialize(first); initialize(second);
        first.receive(request(2, "resources/list")); CTEST_COMPARE(next(first)["result"].object()["resources"].array().size(), 1);
        first.receive(request(3, "resources/templates/list")); CTEST_COMPARE(next(first)["result"].object()["resourceTemplates"].array().size(), 1);
        first.receive(request(4, "resources/read", {{"uri", "fixture://value"}})); CTEST_COMPARE(next(first)["result"].object()["contents"].array().size(), 1);
        first.receive(request(5, "prompts/get", {{"name", "summary"}})); CTEST_COMPARE(next(first)["result"].object()["messages"].array().size(), 1);
        first.receive(request(6, "resources/subscribe", {{"uri", "fixture://value"}})); CTEST_CHECK(next(first).contains("result"));
        first.notify("notifications/resources/updated", {{"uri", "fixture://value"}});
        second.notify("notifications/resources/updated", {{"uri", "fixture://value"}});
        CTEST_COMPARE(next(first)["params"].object()["uri"].text(), "fixture://value"); CTEST_CHECK(second.takeMessages().empty());
        first.receive(request(7, "resources/unsubscribe", {{"uri", "fixture://value"}})); CTEST_CHECK(next(first).contains("result"));
        first.notify("notifications/resources/updated", {{"uri", "fixture://value"}}); CTEST_CHECK(first.takeMessages().empty());
        o.handlers["tools/call"] = [](const auto&, const auto&) { return ii::json::Object{{"content", ii::json::Array{ii::json::Object{{"type", "resource_link"}, {"uri", "fixture://value"}, {"name", "value"}}}}, {"structuredContent", ii::json::Object{{"n", 7}}}}; };
        m::ServerSession legacy(o); initialize(legacy, {}, "2025-03-26");
        const auto value = call(legacy, 2, "echo"); CTEST_CHECK(!value.contains("structuredContent"));
        CTEST_COMPARE(value["content"].array().size(), 2);
        for (const auto& block : value["content"].array()) CTEST_COMPARE(block.object()["type"].text(), "text");
    }
    void requestDeadlinesLimitsAndClose() {
        auto o = options(); o.requestTimeoutMs = 30; o.maxMessageBytes = 1024; o.maxQueuedBytes = 1024;
        std::atomic_int closed = 0;
        o.onClosed = [&](const std::string&) { ++closed; };
        o.handlers["test/wait"] = [](const auto&, const m::ServerRequestContext& c) {
            while (!c.cancellation.isCancelled()) std::this_thread::sleep_for(1ms);
            c.cancellation.throwIfCancelled(); return ii::json::Object{};
        };
        o.handlers["test/large"] = [](const auto&, const auto&) { return ii::json::Object{{"text", std::string(2048, 'x')}}; };
        m::ServerSession s(o); initialize(s);
        s.receive(request(2, "test/wait")); CTEST_COMPARE(next(s)["error"].object()["code"].int32(), -32000);
        s.receive(request(3, "test/large")); CTEST_COMPARE(next(s)["error"].object()["code"].int32(), -32000);
        s.receive(request(4, "ping")); CTEST_CHECK(next(s).contains("result"));
        auto invalid = request(5, "ping"); invalid["id"] = nullptr;
        s.receive(invalid); CTEST_COMPARE(next(s)["error"].object()["code"].int32(), -32600);
        try { s.receive(request(4, "ping")); agent_ctest::fail(__FILE__, __LINE__, "Reused request ID accepted"); }
        catch (const Error& e) { CTEST_COMPARE(int(e.code()), int(ErrorCode::ProtocolError)); }
        CTEST_CHECK(s.isClosed()); s.close(); s.close(); CTEST_COMPARE(closed.load(), 1);
    }
    void exportedReadHistoryDoesNotCrossConnections() {
        agent_ctest::Workspace root; iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(root.join("existing.txt")); CTEST_CHECK(agent_files::openWrite(file,filePathForIO)); agent_files::write(file,"original"); file.close();
        auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, root.path());
        a::McpServerOptions config; config.workingDirectory = root.path();
        const auto o = a::mcpServerOptions(registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass), config);
        m::ServerSession first(o), second(o); initialize(first); initialize(second);
        CTEST_CHECK(!call(first, 2, "Read", {{"path", "existing.txt"}})["isError"].flag());
        CTEST_CHECK(call(second, 2, "Write", {{"path", "existing.txt"}, {"content", "other client"}})["isError"].flag());
        CTEST_CHECK(!call(first, 3, "Write", {{"path", "existing.txt"}, {"content", "owner"}})["isError"].flag());
        CTEST_CHECK(agent_files::openRead(file,filePathForIO)); CTEST_COMPARE(agent_files::read(file,file.size()), std::string("owner"));
    }
    void parallelReadersAndExclusiveWriter() {
        agent_ctest::Workspace root; std::atomic_int active = 0; std::atomic_bool release = false, writer = false;
        auto registry = std::make_shared<a::ToolRegistry>();
        a::Tool read; read.definition = {"reader", "read", {{"type", "object"}}, {}, true, true};
        read.execute = [&](const auto&, const a::ToolContext& c) {
            ++active; while (!release && !c.cancellation.isCancelled()) std::this_thread::sleep_for(1ms); --active;
            c.cancellation.throwIfCancelled(); return a::ToolResult{"read"};
        }; registry->add(read);
        a::Tool write; write.definition = {"writer", "write", {{"type", "object"}}};
        write.execute = [&](const auto&, const auto&) { writer = true; return a::ToolResult{"write", {{"readers", active.load()}}}; }; registry->add(write);
        a::McpServerOptions config; config.workingDirectory = root.path();
        const auto o = a::mcpServerOptions(registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass), config);
        m::ServerSession first(o), second(o); initialize(first); initialize(second);
        first.receive(request(2, "tools/call", {{"name", "reader"}})); second.receive(request(2, "tools/call", {{"name", "reader"}}));
        CTEST_WAIT_COMPARE(active.load(), 2);
        first.receive(request(3, "tools/call", {{"name", "writer"}}));
        CTEST_CHECK(first.takeMessages(30).empty()); CTEST_CHECK(!writer.load()); release = true;
        std::vector<ii::json::Item> messages; auto timer=std::chrono::steady_clock::now(); timer=std::chrono::steady_clock::now();
        while (messages.size() < 2 && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-timer).count() < 3000) messages.append_range(first.takeMessages(100));
        CTEST_COMPARE(messages.size(), 2); CTEST_CHECK(writer.load());
        for (const auto& message : messages) if (message.object()["id"] == 3)
            CTEST_COMPARE(message.object()["result"].object()["structuredContent"].object()["readers"].int32(), 0);
        CTEST_COMPARE(next(second)["id"].int32(), 2);
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    McpServerTests tests;
    runner.run("graphqlCrudShellAndSkillShareTheMcpSession", [&] { tests.graphqlCrudShellAndSkillShareTheMcpSession(); });
    runner.run("procedureControlIsConnectionBoundAndAvailableDuringAgentRun", [&] { tests.procedureControlIsConnectionBoundAndAvailableDuringAgentRun(); });
    runner.run("teamMcpRoutesBindOnlyTheCallingConnection", [&] { tests.teamMcpRoutesBindOnlyTheCallingConnection(); });
    runner.run("clearControlInterruptsActiveRunAndDoesNotAcceptForeignSessionIds", [&] { tests.clearControlInterruptsActiveRunAndDoesNotAcceptForeignSessionIds(); });
    runner.run("sessionEndFollowsConversationReplacementAndConnectionClose", [&] { tests.sessionEndFollowsConversationReplacementAndConnectionClose(); });
    runner.run("permissionInspectionAndFileReloadUseHostWorkspace", [&] { tests.permissionInspectionAndFileReloadUseHostWorkspace(); });
    runner.run("subagentConnectionsAreIsolatedAndClosedChildrenStop", [&] { tests.subagentConnectionsAreIsolatedAndClosedChildrenStop(); });
    runner.run("skillCatalogAndInvocationUseTheConnectionConversation", [&] { tests.skillCatalogAndInvocationUseTheConnectionConversation(); tests.builtinIsoSkillUsesTheConnectionConversation(); });
    runner.run("urgentInputBypassesTheRunningConversationLock", [&] { tests.urgentInputBypassesTheRunningConversationLock(); });
    runner.run("newConversationPreservesPreviousBackgroundShells", [&] { tests.newConversationPreservesPreviousBackgroundShells(); });
    runner.run("shellControlsShareAgentIdentityAndInterruptDuringRun", [&] { tests.shellControlsShareAgentIdentityAndInterruptDuringRun(); });
    runner.run("taskToolsAreConnectionBoundAndShareAgentState", [&] { tests.taskToolsAreConnectionBoundAndShareAgentState(); });
    runner.run("lifecycleAndValidation", [&] { tests.lifecycleAndValidation(); });
    runner.run("progressAndStructuredResult", [&] { tests.progressAndStructuredResult(); });
    runner.run("boundedRequestsAndCancellation", [&] { tests.boundedRequestsAndCancellation(); });
    runner.run("snapshotsAndSessionIsolation", [&] { tests.snapshotsAndSessionIsolation(); });
    runner.run("reverseRequestAndTimeout", [&] { tests.reverseRequestAndTimeout(); });
    runner.run("legacyBatchAndModernRejection", [&] { tests.legacyBatchAndModernRejection(); });
    runner.run("oversizedLegacyResponseKeepsBatchMembership", [&] { tests.oversizedLegacyResponseKeepsBatchMembership(); });
    runner.run("exportedToolsKeepPolicyAndContent", [&] { tests.exportedToolsKeepPolicyAndContent(); });
    runner.run("structuredOutputTextIsNotDuplicated", [&] { tests.structuredOutputTextIsNotDuplicated(); });
    runner.run("manualCompactionIsConnectionBound", [&] { tests.manualCompactionIsConnectionBound(); });
    runner.run("localAgentConversationsAreIsolated", [&] { tests.localAgentConversationsAreIsolated(); });
    runner.run("resourcesPromptsSubscriptionsAndLegacyContent", [&] { tests.resourcesPromptsSubscriptionsAndLegacyContent(); });
    runner.run("requestDeadlinesLimitsAndClose", [&] { tests.requestDeadlinesLimitsAndClose(); });
    runner.run("exportedReadHistoryDoesNotCrossConnections", [&] { tests.exportedReadHistoryDoesNotCrossConnections(); });
    runner.run("parallelReadersAndExclusiveWriter", [&] { tests.parallelReadersAndExclusiveWriter(); });
    return runner.result();
}
