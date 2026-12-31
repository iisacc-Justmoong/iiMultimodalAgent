#include "NativeFixture.h"
#include <PathInfo.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <filesystem>
#include <memory>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iiMultimodalAgent/mcp/Server.h>
#include "EventWait.h"
#include <atomic>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
class Model final:public a::Model {
public:
    std::atomic<bool> search=false,slow=false,started=false;ii::json::Object seen;
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken& token,const TextCallback&)override {
        started=true;while(slow&&!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));token.throwIfCancelled();
        if(!search)return {"Acknowledged."};
        if(request.messages.back().role==a::MessageRole::Tool){seen=request.messages.back().data;return {"History found."};}
        if(std::none_of(request.tools.begin(),request.tools.end(),[](const auto& t){return t.name=="SessionSearch";}))throw std::runtime_error("Missing eager SessionSearch");
        return {{},{{"search","SessionSearch",{{"query","DEPLOY_LABEL"}}}}};
    }
};
struct Fixture {
    agent_ctest::Workspace root;std::string work=root.join("work");
    std::shared_ptr<Model> model=std::make_shared<Model>();std::shared_ptr<a::ToolRegistry> tools=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::RulePolicy> policy=std::make_shared<a::RulePolicy>();a::EngineOptions options{.decision={.enabled=false}};
    Fixture(){iiFileProvider::fsio::ensureDirectory(work);a::registerWorkspaceTools(*tools,work);options.sessionsDirectory=root.join("sessions");
        options.sessionHistoryEnabled=true;options.skills.enabled=false;options.projectContext.enabled=false;options.toolSearch.enabled=false;options.compaction.automatic=false;}
};
ii::json::Object api(a::Api& host,const std::string& method,ii::json::Object params={},const std::string& credential=std::string(48,'a')) {
    return host.dispatch(method,params,credential).result.get().object();
}
ii::json::Object rpc(iiMultimodalAgent::mcp::ServerSession& server,int id,const std::string& method,ii::json::Object params={}) {
    server.receive(ii::json::Object{{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",params}});
    for(int i=0;i<300;++i)for(const auto& item:server.takeMessages(10))if(item.object()["id"]==id)return item.object();
    throw std::runtime_error("MCP response timed out");
}
}
class SessionHistoryEngineTests final {
public:
    void modelSearchFindsSavedSessionAndDirectSearchDoesNotMutateHistory() {
        Fixture f;a::Engine engine(f.model,f.tools,f.policy,f.options);
        auto old=engine.createSession("fixture",f.work).id;CTEST_COMPARE(engine.run({old,"DEPLOY_LABEL is ORCHID"}).result.get().status,a::RunStatus::Completed);
        const auto current=engine.createSession("fixture",f.work).id;f.model->search=true;
        const auto result=engine.run({current,"Find the previous deployment label."}).result.get();CTEST_COMPARE(result.status,a::RunStatus::Completed);
        const auto found=f.model->seen["matches"].array();CTEST_COMPARE(found.size(),1);CTEST_COMPARE(found.front().object()["session_id"].text(),old);
        const auto count=engine.session(current).messages.size();CTEST_CHECK(!engine.runSessionSearch(current,{{"query","ORCHID"}}).isError);
        CTEST_COMPARE(engine.session(current).messages.size(),count);CTEST_COMPARE(engine.session(old).messages.size(),2);
    }
    void activeRunAllowsReadAndExplicitDenyWins() {
        Fixture f;a::Engine engine(f.model,f.tools,f.policy,f.options);const auto id=engine.createSession("fixture",f.work).id;
        f.model->slow=true;auto handle=engine.run({id,"active needle"});CTEST_WAIT_VERIFY(f.model->started,3000);
        const auto searched=engine.runSessionSearch(id,{{"query","active needle"},{"session_ids",ii::json::Array{id}}});CTEST_CHECK(!searched.isError);CTEST_COMPARE(searched.data["matches"].array().size(),1);
        handle.cancel();CTEST_COMPARE(handle.result.get().status,a::RunStatus::Cancelled);f.model->slow=false;
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass,std::vector<a::PermissionRule>{{"SessionSearch",a::PermissionBehavior::Deny}});
        a::Engine denied(f.model,f.tools,policy,f.options);CTEST_CHECK(denied.runSessionSearch(id,{{"query","active needle"},{"session_ids",ii::json::Array{id}}}).isError);
        f.options.sessionHistoryEnabled=false;a::Engine disabled(f.model,f.tools,f.policy,f.options);CTEST_CHECK(!disabled.sessionSearchTool());
        CTEST_THROWS(Error,disabled.runSessionSearch(id,{{"query","needle"}}));
    }
    void apiSeparatesClientsAndRejectsHostScopeArguments() {
        Fixture f;a::ApiOptions options{.engine={.decision={.enabled=false}}};options.stateDirectory=f.root.join("api");options.workingDirectory=f.work;
        options.engine=f.options;options.engine.sessionsDirectory.clear();options.clientTokens={{"society",std::string(48,'a')},{"dreamscapes",std::string(48,'b')}};
        a::Api host(f.model,f.tools,f.policy,options);CTEST_CHECK(api(host,"agent.info")["session_history_enabled"].flag());
        const auto id=api(host,"agent.sessions.create",{{"model","fixture"}})["session_id"].text();
        const auto other=api(host,"agent.sessions.create",{{"model","fixture"}},std::string(48,'b'))["session_id"].text();
        api(host,"agent.run",{{"session_id",id},{"prompt","SOC_SECRET"}});api(host,"agent.run",{{"session_id",other},{"prompt","DREAM_SECRET"}},std::string(48,'b'));
        const auto page=api(host,"agent.sessions.search",{{"session_id",id},{"query","SECRET"},{"session_ids",ii::json::Array{id}}});CTEST_CHECK(!page["is_error"].flag());CTEST_COMPARE(page["result"].object()["matches"].array().size(),1);
        CTEST_THROWS(Error,api(host,"agent.sessions.search",{{"session_id",id},{"query","SECRET"}},std::string(48,'b')));
        CTEST_CHECK(api(host,"agent.sessions.search",{{"session_id",id},{"query","SECRET"},{"session_ids",ii::json::Array{other}}})["is_error"].flag());
        CTEST_CHECK(api(host,"agent.sessions.search",{{"session_id",id},{"query","SECRET"},{"workspace",f.work}})["is_error"].flag());
    }
    void mcpBindsSearchToConnectionAndAdvertisesDefinition() {
        Fixture f;int beforeTools=0;f.options.hooks.push_back([&](const a::HookInput& input,const auto&) {
            if(input.kind==a::HookKind::BeforeTool&&input.call.name=="SessionSearch")++beforeTools;return a::HookResult{};
        });auto engine=std::make_shared<a::Engine>(f.model,f.tools,f.policy,f.options);
        const auto old=engine->createSession("fixture",f.work).id;CTEST_COMPARE(engine->run({old,"MCP_HISTORY_NEEDLE"}).result.get().status,a::RunStatus::Completed);
        a::McpServerOptions options;options.engine=engine;options.model="fixture";options.workingDirectory=f.work;
        options.tools.hooks=f.options.hooks;
        iiMultimodalAgent::mcp::ServerSession server(a::mcpServerOptions(f.tools,f.policy,options));
        const auto init=rpc(server,1,"initialize",{{"protocolVersion","2025-11-25"},{"capabilities",ii::json::Object{}},{"clientInfo",ii::json::Object{{"name","test"},{"version","1"}}}});
        CTEST_CHECK(ii::json::serialize(init).contains("iisacc/sessionHistory"));server.receive(ii::json::Object{{"jsonrpc","2.0"},{"method","notifications/initialized"}});
        const auto found=rpc(server,2,"tools/call",{{"name","SessionSearch"},{"arguments",ii::json::Object{{"query","MCP_HISTORY_NEEDLE"}}}});
        CTEST_CHECK_MESSAGE(!found.contains("error")&&!found["result"].object()["isError"].flag(),ii::json::serialize(found).data());
        CTEST_CHECK_MESSAGE(found["result"].object()["structuredContent"].object()["matches"].array().size()==1,ii::json::serialize(found).data());
        CTEST_COMPARE(beforeTools,1);
        const auto forged=rpc(server,3,"tools/call",{{"name","SessionSearch"},{"arguments",ii::json::Object{{"query","needle"},{"session_id",old}}}});
        CTEST_CHECK(forged.contains("error")||forged["result"].object()["isError"].flag());
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    SessionHistoryEngineTests tests;
    runner.run("modelSearchFindsSavedSessionAndDirectSearchDoesNotMutateHistory", [&] { tests.modelSearchFindsSavedSessionAndDirectSearchDoesNotMutateHistory(); });
    runner.run("activeRunAllowsReadAndExplicitDenyWins", [&] { tests.activeRunAllowsReadAndExplicitDenyWins(); });
    runner.run("apiSeparatesClientsAndRejectsHostScopeArguments", [&] { tests.apiSeparatesClientsAndRejectsHostScopeArguments(); });
    runner.run("mcpBindsSearchToConnectionAndAdvertisesDefinition", [&] { tests.mcpBindsSearchToConnectionAndAdvertisesDefinition(); });
    return runner.result();
}
