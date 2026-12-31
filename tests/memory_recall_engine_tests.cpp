#include "NativeFixture.h"
#include <PathInfo.h>
#include <thread>
#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <chrono>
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
void require(bool value,const char* text){if(!value)throw std::runtime_error(text);}
class Model final:public a::Model {
public:
    std::function<a::ModelReply(const a::ModelRequest&,const CancellationToken&)> action;
    std::atomic<int> selectors=0,mains=0;std::atomic<bool> slow=false,started=false,cancelled=false;
    a::ModelReply generate(const a::ModelRequest& input,const CancellationToken& token,const TextCallback&)override {
        if(action)return action(input,token);
        if(input.responseSchema["properties"].object().contains("selected_memories")) {
            ++selectors;started=true;
            while(slow&&!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if(token.isCancelled()){cancelled=true;token.throwIfCancelled();}
            return {"{\"selected_memories\":[\"topic.md\"]}",{},Usage{11,7}};
        }
        ++mains;
        if(slow) {for(int n=0;n<2000&&!started;++n)std::this_thread::sleep_for(std::chrono::milliseconds(1));require(started,"Selector never started");return {"DONE",{}};}
        if(input.summarizing)return {"Earlier tasks were completed. Project notes remain available.",{}};
        for(const auto& message:input.messages)if(message.metadata.contains("iilocal.memory_recall"))return {message.text,{}};
        return {{},{{"wait"+std::to_string(mains),"Yield",{}}}};
    }
    std::optional<ContextBudget> measure(const a::ModelRequest& request,const CancellationToken&)override {
        ContextBudget b;b.inputTokens=64;for(const auto& message:request.messages)b.inputTokens+=message.text.size()/3+8;b.contextTokens=32768;return b;
    }
};
struct Fixture {
    agent_ctest::Workspace root;std::string work=root.join("work");std::shared_ptr<Model> model=std::make_shared<Model>();
    std::shared_ptr<a::ToolRegistry> tools=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::RulePolicy> policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);a::EngineOptions options{.decision={.enabled=false}};
    Fixture() {
        iiFileProvider::fsio::ensureDirectory(work);a::registerWorkspaceTools(*tools,work);a::Tool wait;
        wait.definition={"Yield","Wait briefly for external work",{{"type","object"},{"properties",ii::json::Object{}}},{},true,true};
        wait.execute=[](const auto&,const auto& token){std::this_thread::sleep_for(std::chrono::milliseconds(10));token.cancellation.throwIfCancelled();return a::ToolResult{"Ready"};};tools->add(wait);
        options.sessionsDirectory=root.join("sessions");options.projectMemoryEnabled=true;options.skills.enabled=false;
        options.projectContext.enabled=false;options.compaction.automatic=false;options.toolSearch.enabled=false;
    }
    std::string seed(a::Engine& engine,const std::string& id,const std::string& secret="MEMORY_RECALLED_741") {
        const auto path=iiFileProvider::fsio::PathInfo(engine.memory(id)["directory"].text()).join("topic.md");
        auto written=engine.runMemoryTool(id,"Write",{{"path",path},{"content","---\ndescription: Project deployment constraints\ntype: project\n---\n"+secret}});
        require(!written.isError,"Memory fixture write failed");return path;
    }
};
ii::json::Object api(a::Api& api,const std::string& method,const ii::json::Object& params={},std::string token=std::string(48,'a')) {return api.dispatch(method,params,token).result.get().object();}
ii::json::Object exchange(iiMultimodalAgent::mcp::ServerSession& server,int id,const std::string& method,ii::json::Object params={}) {
    server.receive(ii::json::Object{{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",params}});
    for(int i=0;i<200;++i)for(const auto& item:server.takeMessages(20))if(item.object()["id"]==id)return item.object();
    throw std::runtime_error("MCP response timed out");
}
}
class MemoryRecallEngineTests final {
public:
    void automaticRecallSurfacesOnceAndClearCanRecallAgain() {
        Fixture f;a::Engine engine(f.model,f.tools,f.policy,f.options);auto id=engine.createSession("fixture",f.work).id;f.seed(engine,id);
        int recalled=0;auto events=[&](const a::Event& e){if(e.kind==a::EventKind::MemoryRecall&&e.data["attached_count"].int32()>0)++recalled;};
        auto run=engine.run({id,"Recall the deployment constraints"},events).result.get();
        CTEST_CHECK_MESSAGE(run.status==a::RunStatus::Completed,(run.errorMessage).c_str());CTEST_CHECK(run.text.contains("MEMORY_RECALLED_741"));
        CTEST_COMPARE(recalled,1);CTEST_COMPARE(run.usage.memoryRecallPromptTokens,11);CTEST_COMPARE(run.usage.memoryRecallGeneratedTokens,7);
        auto messages=engine.session(id).messages;CTEST_COMPARE(std::count_if(messages.begin(),messages.end(),[](const auto& m){return m.metadata.contains("iilocal.memory_recall");}),1);
        const auto calls=f.model->selectors.load();CTEST_CHECK(engine.run({id,"Continue with those constraints"},events).result.get().text.contains("MEMORY_RECALLED_741"));
        CTEST_COMPARE(f.model->selectors.load(),calls);CTEST_COMPARE(recalled,1);
        const auto fork=engine.forkSession(id);CTEST_CHECK(engine.run({fork.id,"Continue the same work"},events).result.get().text.contains("MEMORY_RECALLED_741"));
        CTEST_COMPARE(f.model->selectors.load(),calls);
        const auto clear=engine.clearSession(id);CTEST_CHECK(clear["complete"].flag());
        auto fresh=engine.run({clear["session_id"].text(),"Recall the deployment constraints"},events).result.get();
        CTEST_CHECK(fresh.text.contains("MEMORY_RECALLED_741"));CTEST_COMPARE(f.model->selectors.load(),calls+1);
    }
    void slowSelectorCannotHoldMainModelOrAppendAfterCompletion() {
        Fixture f;f.model->slow=true;a::Engine engine(f.model,f.tools,f.policy,f.options);auto id=engine.createSession("fixture",f.work).id;f.seed(engine,id);
        auto run=engine.run({id,"A prompt with enough context"}).result.get();CTEST_COMPARE(run.status,a::RunStatus::Completed);CTEST_COMPARE(run.text,"DONE");
        CTEST_CHECK(f.model->started);CTEST_CHECK(f.model->cancelled);CTEST_COMPARE(f.model->mains.load(),1);
        const auto messages=engine.session(id).messages;CTEST_CHECK(std::none_of(messages.begin(),messages.end(),[](const auto& m){return m.metadata.contains("iilocal.memory_recall");}));
    }
    void compactionRetainsTheRealQuestionAndResetsRecallDeduplication() {
        Fixture f;f.options.compaction.keepRecentGroups=1;a::Engine engine(f.model,f.tools,f.policy,f.options);
        const auto id=engine.createSession("fixture",f.work).id;f.seed(engine,id);
        auto run=engine.run({id,"Recall the deployment constraints"}).result.get();CTEST_CHECK(run.text.contains("MEMORY_RECALLED_741"));
        auto before=engine.session(id);const auto user=std::find_if(before.messages.cbegin(),before.messages.cend(),[](const auto& m){return m.text=="Recall the deployment constraints";});
        CTEST_CHECK(user!=before.messages.cend());a::CompactRequest compact;compact.sessionId=id;
        auto result=engine.compact(compact).result.get();CTEST_CHECK_MESSAGE(result.status==a::RunStatus::Completed,(result.errorMessage).c_str());
        const auto stored=engine.session(id);CTEST_COMPARE(stored.compactions.back().retainedUserMessageId,user->id);
        const auto visible=a::modelMessages(stored);CTEST_CHECK(std::none_of(visible.cbegin(),visible.cend(),[](const auto& m){return m.metadata.contains("iilocal.memory_recall");}));
        const auto count=f.model->selectors.load();CTEST_CHECK(engine.run({id,"Recall the deployment constraints again"}).result.get().text.contains("MEMORY_RECALLED_741"));
        CTEST_COMPARE(f.model->selectors.load(),count+1);
    }
    void urgentInputCancelsTheOldSelectionBeforeStartingAnother() {
        Fixture f;std::atomic<bool> selectorStarted=false,mainStarted=false,oldCancelled=false;std::atomic<int> turns=0;
        f.model->action=[&](const a::ModelRequest& input,const CancellationToken& token)->a::ModelReply {
            if(input.responseSchema["properties"].object().contains("selected_memories")) {
                const auto query=ii::json::read_document(input.messages.front().text).value_or(ii::json::Item{}).object()["query"].text();
                if(query.starts_with("OLD")) {
                    selectorStarted=true;while(!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));oldCancelled=true;token.throwIfCancelled();
                }
                return {"{\"selected_memories\":[\"new.md\"]}",{},Usage{9,5}};
            }
            for(const auto& message:input.messages)if(message.metadata.contains("iilocal.memory_recall"))return {message.text,{}};
            if(std::any_of(input.messages.cbegin(),input.messages.cend(),[](const auto& m){return m.text.starts_with("NEW");}))
                return {{},{{"wait"+std::to_string(++turns),"Yield",{}}}};
            mainStarted=true;while(!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));token.throwIfCancelled();return {};
        };
        a::Engine engine(f.model,f.tools,f.policy,f.options);const auto id=engine.createSession("fixture",f.work).id;f.seed(engine,id,"OLD_NOTE_412");
        const auto path=iiFileProvider::fsio::PathInfo(engine.memory(id)["directory"].text()).join("new.md");
        CTEST_CHECK(!engine.runMemoryTool(id,"Write",{{"path",path},{"content","---\ndescription: New requirement\n---\nNEW_NOTE_853"}}).isError);
        auto run=engine.run({id,"OLD deployment question"});CTEST_WAIT_VERIFY(selectorStarted&&mainStarted,3000);
        engine.enqueueInput(id,{{"text","NEW deployment question"},{"priority","now"}});
        auto result=run.result.get();CTEST_CHECK_MESSAGE(result.status==a::RunStatus::Completed,(result.errorMessage).c_str());
        CTEST_CHECK(oldCancelled);CTEST_CHECK(result.text.contains("NEW_NOTE_853"));CTEST_CHECK(!result.text.contains("OLD_NOTE_412"));
    }
    void explicitRecallUsesPrivateApiOwnerAndMcpConnection() {
        Fixture f;a::ApiOptions options{.engine={.decision={.enabled=false}}};options.stateDirectory=f.root.join("api");options.workingDirectory=f.work;
        options.engine=f.options;options.engine.sessionsDirectory.clear();options.clientTokens={{"society",std::string(48,'a')},{"dreamscapes",std::string(48,'b')}};
        a::Api host(f.model,f.tools,f.policy,options);
        const auto first=api(host,"agent.sessions.create",{{"model","fixture"}})["session_id"].text();
        const auto second=api(host,"agent.sessions.create",{{"model","fixture"}},std::string(48,'b'))["session_id"].text();
        auto path=iiFileProvider::fsio::PathInfo(api(host,"agent.memory.get",{{"session_id",first}})["directory"].text()).join("topic.md");
        CTEST_CHECK(!api(host,"agent.memory.write",{{"session_id",first},{"path",path},{"content","---\ndescription: Deployment\n---\nOWNER_SECRET_52"}})["is_error"].flag());
        auto answer=api(host,"agent.memory.recall",{{"session_id",first},{"query","Explain deployment constraints"}});
        CTEST_CHECK(ii::json::serialize(answer).contains("OWNER_SECRET_52"));
        auto isolated=api(host,"agent.memory.recall",{{"session_id",second},{"query","Explain deployment constraints"}},std::string(48,'b'));
        CTEST_CHECK(!ii::json::serialize(isolated).contains("OWNER_SECRET_52"));CTEST_COMPARE(isolated["status"].text(),"no_candidates");
        CTEST_THROWS(Error,api(host,"agent.memory.recall",{{"session_id",first},{"query","Recall this"}},std::string(48,'b')));
        auto engine=std::make_shared<a::Engine>(f.model,f.tools,f.policy,f.options);auto id=engine->createSession("fixture",f.work).id;f.seed(*engine,id,"MCP_SECRET_84");
        a::McpServerOptions mcp;mcp.engine=engine;mcp.model="fixture";mcp.workingDirectory=f.work;
        iiMultimodalAgent::mcp::ServerSession server(a::mcpServerOptions(f.tools,f.policy,mcp));
        auto initialized=exchange(server,1,"initialize",{{"protocolVersion","2025-03-26"},{"capabilities",ii::json::Object{}},{"clientInfo",ii::json::Object{{"name","fixture"},{"version","1"}}}});
        CTEST_CHECK(initialized.contains("result"));server.receive(ii::json::Object{{"jsonrpc","2.0"},{"method","notifications/initialized"}});
        auto result=exchange(server,2,"tools/call",{{"name","iiLocalLLM.agent.memory.recall"},{"arguments",ii::json::Object{{"query","Explain deployment constraints"}}}});
        CTEST_CHECK_MESSAGE(ii::json::serialize(result).contains("MCP_SECRET_84"),ii::json::serialize(result).data());
        auto forged=exchange(server,3,"tools/call",{{"name","iiLocalLLM.agent.memory.recall"},{"arguments",ii::json::Object{{"query","Explain deployment constraints"},{"session_id",id}}}});
        CTEST_CHECK(forged.contains("error")||forged["result"].object()["isError"].flag());
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    MemoryRecallEngineTests tests;
    runner.run("automaticRecallSurfacesOnceAndClearCanRecallAgain", [&] { tests.automaticRecallSurfacesOnceAndClearCanRecallAgain(); });
    runner.run("slowSelectorCannotHoldMainModelOrAppendAfterCompletion", [&] { tests.slowSelectorCannotHoldMainModelOrAppendAfterCompletion(); });
    runner.run("compactionRetainsTheRealQuestionAndResetsRecallDeduplication", [&] { tests.compactionRetainsTheRealQuestionAndResetsRecallDeduplication(); });
    runner.run("urgentInputCancelsTheOldSelectionBeforeStartingAnother", [&] { tests.urgentInputCancelsTheOldSelectionBeforeStartingAnother(); });
    runner.run("explicitRecallUsesPrivateApiOwnerAndMcpConnection", [&] { tests.explicitRecallUsesPrivateApiOwnerAndMcpConnection(); });
    return runner.result();
}
