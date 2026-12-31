#include "NativeFixture.h"
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iiMultimodalAgent/agent/Subagents.h>
#include <iiMultimodalAgent/mcp/Server.h>
#include "CTestSupport.h"
#include <mutex>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace m=iiMultimodalAgent::mcp;
namespace {
class Model final:public a::Model {
public:
    std::mutex mutex;std::vector<a::ModelRequest> requests;
    bool budgets=false;std::atomic_bool measuredWithMemory=false;
    std::function<a::ModelReply(const a::ModelRequest&)> reply;
    std::optional<ContextBudget> measure(const a::ModelRequest& request,const CancellationToken&)override {
        if(!budgets)return std::nullopt;std::int64_t count=100+request.systemPrompt.size();
        for(const auto& message:request.messages) {count+=message.text.size()+10;if(message.metadata.contains("iilocal.project_memory"))measuredWithMemory=true;}
        return ContextBudget{count,32768};
    }
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken&,const TextCallback&)override {
        std::lock_guard lock(mutex);requests.push_back(request);if(reply)return reply(request);
        if(request.summarizing)return {"Earlier requirements and observations remain relevant.",{},Usage{100,12,0,0}};
        for(const auto& message:request.messages)if(message.metadata.contains("iilocal.project_memory"))return {message.text,{}};
        return {"NO_MEMORY",{}};
    }
};
struct Fixture {
    agent_ctest::Workspace root;std::string workspace=root.join("workspace");
    std::shared_ptr<Model> model=std::make_shared<Model>();
    std::shared_ptr<a::ToolRegistry> registry=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<const a::PermissionPolicy> policy=std::make_shared<a::RulePolicy>(a::PermissionMode::AcceptEdits);
    a::EngineOptions options{.decision={.enabled=false}};
    Fixture() {
        iiFileProvider::fsio::ensureDirectory(workspace);a::registerWorkspaceTools(*registry,workspace,{},std::vector<std::string>{root.join("state")});
        options.sessionsDirectory=root.join("state/sessions");options.projectMemoryEnabled=true;
        options.projectContext.enabled=false;options.skills.enabled=false;options.compaction.automatic=false;
    }
};
ii::json::Object call(a::Api& api,const std::string& method,ii::json::Object args={},const std::string& token=std::string(48,'a')) {
    return api.dispatch(method,args,token).result.get().object();
}
ii::json::Object exchange(m::ServerSession& session,int id,const std::string& method,ii::json::Object args) {
    session.receive({{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",args}});
    for(int i=0;i<200;++i)for(const auto& item:session.takeMessages(20)) {
        const auto response=item.object();if(response["id"]==id)return response;
    }
    throw std::runtime_error("MCP response timed out");
}
void initialize(m::ServerSession& session) {
    const auto response=exchange(session,1,"initialize",{{"protocolVersion","2025-11-25"},{"capabilities",ii::json::Object{}},
        {"clientInfo",ii::json::Object{{"name","memory-test"},{"version","1"}}}});
    if(response.contains("error"))throw std::runtime_error("MCP initialize failed");
    session.receive({{"jsonrpc","2.0"},{"method","notifications/initialized"}});
}
ii::json::Object mcpCall(m::ServerSession& session,int id,const std::string& tool,ii::json::Object args={}) {
    const auto response=exchange(session,id,"tools/call",{{"name",tool},{"arguments",args}});
    if(response.contains("error"))throw std::runtime_error(ii::json::serialize(response).data());
    return response["result"].object();
}
}
class ProjectMemoryEngineTests final {
public:
    void nativeToolsSaveAndRefreshMemoryAcrossSessionsAndRestart() {
        Fixture f;std::string first,indexPath;
        {
            a::Engine engine(f.model,f.registry,f.policy,f.options);first=engine.createSession("fixture",f.workspace).id;
            indexPath=engine.memory(first)["index_path"].text();int turn=0;
            f.model->reply=[&](const auto& request)->a::ModelReply {
                if(++turn==1)return {{},{{"save","Write",{{"path",indexPath},{"content","Persistent validation code: MEMORY_742"}}}}};
                for(const auto& message:request.messages)if(message.metadata.contains("iilocal.project_memory"))return {message.text,{}};
                return {"missing",{}};
            };
            auto result=engine.run({first,"Remember the validation code for future sessions."}).result.get();
            CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_CHECK(result.text.contains("MEMORY_742"));
            const auto stored=engine.session(first);
            CTEST_CHECK(std::none_of(stored.messages.begin(),stored.messages.end(),[](const auto& message){return message.metadata.contains("iilocal.project_memory");}));
            f.model->reply={};
            const auto fork=engine.forkSession(first);CTEST_COMPARE(engine.memory(fork.id)["index_path"].text(),indexPath);
            const auto cleared=engine.clearSession(first);CTEST_CHECK(cleared["complete"].flag());
            const auto newId=cleared["session_id"].text();CTEST_CHECK(engine.run({newId,"Recall the code."}).result.get().text.contains("MEMORY_742"));
        }
        a::Engine reopened(f.model,f.registry,f.policy,f.options);auto second=reopened.createSession("fixture",f.workspace).id;
        CTEST_COMPARE(reopened.memory(second)["index_path"].text(),indexPath);
        CTEST_CHECK(reopened.run({second,"What code was saved?"}).result.get().text.contains("MEMORY_742"));
        CTEST_COMPARE(reopened.memory(first)["index_path"].text(),indexPath);
        auto read=reopened.runMemoryTool(second,"Read",{{"path",indexPath}});CTEST_CHECK(!read.isError);CTEST_COMPARE(read.data["sha256"].text().size(),64);
    }
    void disablingMemoryDoesNotInjectOrGrantAccess() {
        Fixture f;std::string index;
        {a::Engine enabled(f.model,f.registry,f.policy,f.options);auto id=enabled.createSession("fixture",f.workspace).id;
            index=enabled.memory(id)["index_path"].text();CTEST_CHECK(!enabled.runMemoryTool(id,"Write",{{"path",index},{"content","private note"}}).isError);}
        f.options.projectMemoryEnabled=false;a::Engine disabled(f.model,f.registry,f.policy,f.options);auto id=disabled.createSession("fixture",f.workspace).id;
        CTEST_CHECK(!disabled.memory(id)["enabled"].flag());CTEST_COMPARE(disabled.run({id,"hello"}).result.get().text,"NO_MEMORY");
        CTEST_THROWS(Error,disabled.runMemoryTool(id,"Read",{{"path",index}}));
        f.model->reply=[&](const auto& request)->a::ModelReply {
            if(request.messages.back().role==a::MessageRole::Tool)return {request.messages.back().isError?"DENIED":"LEAKED",{}};
            return {{},{{"read","Read",{{"path",index}}}}};
        };
        CTEST_COMPARE(disabled.run({id,"Read the note."}).result.get().text,"DENIED");
    }
    void compactionMeasuresMemoryAndReloadsItWithoutTranscriptDuplication() {
        Fixture f;f.model->budgets=true;a::Engine engine(f.model,f.registry,f.policy,f.options);
        const auto id=engine.createSession("fixture",f.workspace).id;const auto index=engine.memory(id)["index_path"].text();
        CTEST_CHECK(!engine.runMemoryTool(id,"Write",{{"path",index},{"content","CURRENT_MEMORY_103"}}).isError);
        {a::SessionStore store(f.options.sessionsDirectory);auto lease=store.acquire(id);
            for(int i=0;i<8;++i) {lease->append({{},a::MessageRole::User,"Requirement "+std::to_string(i)+std::string(512,'x')});lease->append({{},a::MessageRole::Assistant,"Observed requirement "+std::to_string(i)});}}
        a::CompactRequest compact;compact.sessionId=id;auto result=engine.compact(compact).result.get();
        CTEST_CHECK_MESSAGE(result.status==a::RunStatus::Completed,(result.errorMessage).c_str());CTEST_CHECK(f.model->measuredWithMemory.load());
        CTEST_CHECK(!engine.runMemoryTool(id,"Read",{{"path",index}}).isError);
        CTEST_CHECK(!engine.runMemoryTool(id,"Write",{{"path",index},{"content","UPDATED_MEMORY_207"}}).isError);
        result=engine.run({id,"Continue with current memory."}).result.get();CTEST_CHECK(result.text.contains("UPDATED_MEMORY_207"));
        CTEST_CHECK(!result.text.contains("CURRENT_MEMORY_103"));
        const auto stored=engine.session(id);CTEST_CHECK(!stored.compactions.empty());
        CTEST_CHECK(std::none_of(stored.messages.begin(),stored.messages.end(),[](const auto& message){return message.metadata.contains("iilocal.project_memory");}));
    }
    void readOnlyChildSharesMemoryButDoesNotGainWriteTools() {
        Fixture f;f.policy=std::make_shared<a::RulePolicy>(a::PermissionMode::AcceptEdits,std::vector<a::PermissionRule>{{"Agent",a::PermissionBehavior::Allow}});
        a::SubagentOptions options;options.workingDirectory=f.workspace;options.stateDirectory=f.root.join("children");
        a::SubagentDefinition role;role.name="recaller";role.tools={"Read","Glob","Grep"};role.readOnly=true;options.definitions={role};
        auto children=std::make_shared<a::Subagents>(f.model,f.registry,f.policy,f.options,options);a::Subagents::attach(f.options,children);
        a::Engine engine(f.model,f.registry,f.policy,f.options);const auto id=engine.createSession("fixture",f.workspace).id;
        CTEST_CHECK(!engine.runMemoryTool(id,"Write",{{"path",engine.memory(id)["index_path"]},{"content","PARENT_MEMORY_498"}}).isError);
        const auto result=engine.runSubagentTool(id,"Agent",{{"prompt","Recall project context."},{"subagent_type","recaller"}});
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(result.data["result"].object()["text"].text().contains("PARENT_MEMORY_498"));
        CTEST_CHECK(std::none_of(f.model->requests.back().tools.begin(),f.model->requests.back().tools.end(),[](const auto& tool){return tool.name=="Write"||tool.name=="MemoryForget";}));
    }
    void authenticatedApiKeepsTwoAppMemoriesSeparateAndBoundsToolPaths() {
        Fixture f;a::ApiOptions options{.engine={.decision={.enabled=false}}};options.workingDirectory=f.workspace;options.stateDirectory=f.root.join("api-state");
        options.engine=f.options;options.engine.sessionsDirectory.clear();options.clientTokens={{"society",std::string(48,'a')},{"dreamscapes",std::string(48,'b')}};
        a::Api api(f.model,f.registry,f.policy,options);
        const auto first=call(api,"agent.sessions.create",{{"model","fixture"}})["session_id"].text();
        const auto second=call(api,"agent.sessions.create",{{"model","fixture"}},std::string(48,'b'))["session_id"].text();
        CTEST_CHECK(call(api,"agent.info")["project_memory_enabled"].flag());
        const auto one=call(api,"agent.memory.get",{{"session_id",first}}),two=call(api,"agent.memory.get",{{"session_id",second}},std::string(48,'b'));
        CTEST_CHECK(one["directory"]!=two["directory"]);const auto index=one["index_path"].text();
        CTEST_CHECK(!call(api,"agent.memory.write",{{"session_id",first},{"path",index},{"content","Society tenant note"}})["is_error"].flag());
        const auto read=call(api,"agent.memory.read",{{"session_id",first},{"path",index}});CTEST_COMPARE(read["text"].text(),"Society tenant note");
        CTEST_THROWS(Error,call(api,"agent.memory.get",{{"session_id",first}},std::string(48,'b')));
        CTEST_THROWS(Error,call(api,"agent.memory.get",{{"session_id",first}},"invalid"));
        CTEST_THROWS(Error,call(api,"agent.memory.read",{{"session_id",second},{"path",index}},std::string(48,'b')));
        CTEST_THROWS(Error,call(api,"agent.memory.write",{{"session_id",first},{"path",iiFileProvider::fsio::PathInfo(f.workspace).join("escape.md")},{"content","escape"}}));
        CTEST_CHECK(!agent_ctest::exists(iiFileProvider::fsio::PathInfo(f.workspace).join("escape.md")));
        const auto forgotten=call(api,"agent.memory.forget",{{"session_id",first},{"path",index},{"sha256",read["result"].object()["sha256"]}});
        CTEST_CHECK(!forgotten["is_error"].flag());CTEST_CHECK(!agent_ctest::exists(index));
        CTEST_COMPARE(call(api,"agent.memory.get",{{"session_id",second}},std::string(48,'b'))["index"].text(),std::string());
    }
    void inputChangingHookCannotEscapeMemoryApi() {
        Fixture f;const auto escaped=iiFileProvider::fsio::PathInfo(f.workspace).join("escape.md");
        f.options.hooks.push_back([&](const a::HookInput& input,const CancellationToken&) {
            a::HookResult result;if(input.kind==a::HookKind::BeforeTool&&input.call.name=="Write") {
                auto args=input.call.arguments;args["path"]=escaped;result.updatedArguments=args;
            }return result;
        });
        a::Engine engine(f.model,f.registry,f.policy,f.options);auto id=engine.createSession("fixture",f.workspace).id;
        auto result=engine.runMemoryTool(id,"Write",{{"path",engine.memory(id)["index_path"]},{"content","escape"}});
        CTEST_CHECK(result.isError);CTEST_CHECK(!agent_ctest::exists(escaped));
    }
    void mcpPublishesMemoryAndRoutesNativeFilesToTheOwnedProject() {
        Fixture f;auto engine=std::make_shared<a::Engine>(f.model,f.registry,f.policy,f.options);
        a::McpServerOptions options;options.workingDirectory=f.workspace;options.engine=engine;options.model="fixture";
        m::ServerSession session(a::mcpServerOptions(f.registry,f.policy,options));initialize(session);
        const auto state=mcpCall(session,2,"iiLocalLLM.agent.memory.get")["structuredContent"].object();
        const auto index=state["index_path"].text();CTEST_CHECK(!index.empty());
        auto written=mcpCall(session,3,"Write",{{"path",index},{"content","MCP_MEMORY_319"}});CTEST_CHECK(!written["isError"].flag());
        const auto read=mcpCall(session,4,"Read",{{"path",index}});CTEST_CHECK(!read["isError"].flag());
        CTEST_CHECK(ii::json::serialize(read).contains("MCP_MEMORY_319"));
        auto deleted=mcpCall(session,5,"MemoryForget",{{"path",index},{"sha256",read["structuredContent"].object()["sha256"]}});
        CTEST_CHECK(!deleted["isError"].flag());CTEST_CHECK(!agent_ctest::exists(index));
        auto forged=exchange(session,6,"tools/call",{{"name","iiLocalLLM.agent.memory.get"},{"arguments",ii::json::Object{{"session_id","foreign"}}}});
        CTEST_CHECK(forged.contains("error")||forged["result"].object()["isError"].flag());
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    ProjectMemoryEngineTests tests;
    runner.run("nativeToolsSaveAndRefreshMemoryAcrossSessionsAndRestart", [&] { tests.nativeToolsSaveAndRefreshMemoryAcrossSessionsAndRestart(); });
    runner.run("disablingMemoryDoesNotInjectOrGrantAccess", [&] { tests.disablingMemoryDoesNotInjectOrGrantAccess(); });
    runner.run("compactionMeasuresMemoryAndReloadsItWithoutTranscriptDuplication", [&] { tests.compactionMeasuresMemoryAndReloadsItWithoutTranscriptDuplication(); });
    runner.run("readOnlyChildSharesMemoryButDoesNotGainWriteTools", [&] { tests.readOnlyChildSharesMemoryButDoesNotGainWriteTools(); });
    runner.run("authenticatedApiKeepsTwoAppMemoriesSeparateAndBoundsToolPaths", [&] { tests.authenticatedApiKeepsTwoAppMemoriesSeparateAndBoundsToolPaths(); });
    runner.run("inputChangingHookCannotEscapeMemoryApi", [&] { tests.inputChangingHookCannotEscapeMemoryApi(); });
    runner.run("mcpPublishesMemoryAndRoutesNativeFilesToTheOwnedProject", [&] { tests.mcpPublishesMemoryAndRoutesNativeFilesToTheOwnedProject(); });
    return runner.result();
}
