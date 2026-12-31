#include "NativeFixture.h"
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <memory>
#include "iiMultimodalAgent/agent/Api.h"
#include "iiMultimodalAgent/agent/DecisionProtocol.h"
#include "iiMultimodalAgent/agent/Subagents.h"
#include "EventWait.h"
#include <atomic>
#include <chrono>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
class Model final:public a::Model {
public:
    std::atomic_int calls=0;
    std::function<a::ModelReply(const a::ModelRequest&)> next=[](const auto&){return a::ModelReply{"done"};};
    a::ModelReply generate(const a::ModelRequest& r,const CancellationToken&,const TextCallback&)override{++calls;return next(r);}
};
struct Host {
    agent_ctest::Workspace root;std::string workspace=root.join("work");
    std::shared_ptr<Model> model=std::make_shared<Model>();std::shared_ptr<a::ToolRegistry> registry=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::PermissionPolicy> policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    a::EngineOptions options;
    Host(){iiFileProvider::fsio::ensureDirectory(workspace);options.sessionsDirectory=root.join("sessions");options.skills.enabled=false;options.projectContext.enabled=false;options.compaction.automatic=false;options.decision.valueUnit="USD";}
    void tool(std::string name,int& executions){a::Tool t;t.definition={name,name,{{"type","object"}},{},true,true};t.execute=[&executions](const auto& args,const auto&){++executions;return a::ToolResult{"ran",args};};registry->add(t);}
    void profitableRun(){options.decision.profiles={{"run",100,10,1,0.9L}};}
};
}
class DecisionEngineTests final {
public:
    void defaultMissingEconomicsDefersBeforeModelOrHooks(){
        Host h;int hooks=0;h.options.hooks={[&](const auto&,const auto&){++hooks;return a::HookResult{};}};
        a::Engine engine(h.model,h.registry,h.policy,h.options);const auto s=engine.createSession("local",h.workspace);
        const auto r=engine.run({s.id,"work"}).result.get();CTEST_COMPARE(r.status,a::RunStatus::Deferred);CTEST_COMPARE(h.model->calls.load(),0);CTEST_COMPARE(hooks,0);CTEST_COMPARE(r.errorCode,ErrorCode::None);
        CTEST_COMPARE(r.decision["reason"],"missing_host_estimate");CTEST_CHECK(engine.session(s.id).messages.empty());
        const auto records=engine.procedures(s.id)["procedures"].array();bool decision=false;
        for(const auto& entry:records)if(entry.object()["kind"]=="decision"&&entry.object()["phase"]=="completed")decision=true;CTEST_CHECK(decision);
    }
    void lowRunProbabilityAndLowRunValueDoNotGenerate(){
        for(const auto& e:std::vector<a::DecisionEstimate>{{"run",100000,1,0,0.1L},{"run",1,0,1,0.9L}}){Host h;h.options.decision.profiles={e};a::Engine engine(h.model,h.registry,h.policy,h.options);auto s=engine.createSession("local",h.workspace);CTEST_COMPARE(engine.run({s.id,"work"}).result.get().status,a::RunStatus::Deferred);CTEST_COMPARE(h.model->calls.load(),0);}
    }
    void mostValuableToolExecutesOnceAndOtherCallsAreClosed(){
        Host h;h.profitableRun();int likely=0,valuable=0;h.tool("likely",likely);h.tool("valuable",valuable);
        h.options.decision.profiles.push_back({"likely",10,1,2,0.99L});h.options.decision.profiles.push_back({"valuable",100,10,5,0.8L});
        h.model->next=[](const auto& r){return r.messages.back().role==a::MessageRole::Tool?a::ModelReply{"done"}:a::ModelReply{{},{{"l","likely",{}},{"v","valuable",{}}}};};
        a::Engine engine(h.model,h.registry,h.policy,h.options);auto s=engine.createSession("local",h.workspace);auto r=engine.run({s.id,"work"}).result.get();CTEST_COMPARE(r.status,a::RunStatus::Completed);CTEST_COMPARE(likely,0);CTEST_COMPARE(valuable,1);CTEST_COMPARE(h.model->calls.load(),2);
        bool skipped=false;for(const auto& m:engine.session(s.id).messages)if(m.toolCallId=="l")skipped=m.data["not_executed"].flag();CTEST_CHECK(skipped);CTEST_CHECK(a::pendingToolCalls(engine.session(s.id).messages).empty());
    }
    void lowToolValueEndsWithDeferredWithoutRepeatingInference(){
        Host h;h.profitableRun();int executions=0;h.tool("costly",executions);h.options.decision.profiles.push_back({"costly",1,10,5,0.9L});
        h.model->next=[](const auto&){return a::ModelReply{{},{{"c","costly",{}}}};};a::Engine engine(h.model,h.registry,h.policy,h.options);auto s=engine.createSession("local",h.workspace);auto r=engine.run({s.id,"work"}).result.get();CTEST_COMPARE(r.status,a::RunStatus::Deferred);CTEST_COMPARE(executions,0);CTEST_COMPARE(h.model->calls.load(),1);CTEST_CHECK(a::pendingToolCalls(engine.session(s.id).messages).empty());
    }
    void standaloneToolDefersBeforeAnyToolHook(){
        Host h;int executions=0,hooks=0;h.tool("work",executions);
        a::Engine engine(h.model,h.registry,h.policy,h.options);auto s=engine.createSession("local",h.workspace);
        a::ToolContext context{s.id,"direct",h.workspace};engine.bindDecisionContext(context);
        a::ToolRunnerOptions options;options.hooks={[&](const auto&,const auto&){++hooks;return a::HookResult{};}};
        auto result=a::ToolRunner(h.registry,h.policy,options).run({"c","work",{}},context);CTEST_CHECK(result.metadata["iilocal.decision_deferred"].flag());CTEST_COMPARE(executions,0);CTEST_COMPARE(hooks,0);
    }
    void changedHookArgumentsInvalidateTheDecisionReceipt(){
        Host h;h.profitableRun();int executions=0;h.tool("work",executions);
        h.options.decision.inputs=[](const a::DecisionRequest& r){a::DecisionInput in{"USD"};for(const auto& c:r.candidates)in.estimates.push_back({c.id,100,10,1,c.arguments.find("expensive")!=std::string::npos?0.1L:0.9L});return in;};
        h.options.hooks={[](const a::HookInput& input,const auto&){a::HookResult r;if(input.kind==a::HookKind::BeforeTool)r.updatedArguments=ii::json::Object{{"expensive",true}};return r;}};
        h.model->next=[](const auto&){return a::ModelReply{{},{{"c","work",{}}}};};a::Engine engine(h.model,h.registry,h.policy,h.options);auto s=engine.createSession("local",h.workspace);auto r=engine.run({s.id,"work"}).result.get();CTEST_COMPARE(r.status,a::RunStatus::Deferred);CTEST_COMPARE(executions,0);CTEST_COMPARE(r.decision["assessments"].array().front().object()["reason"],"low_probability");
    }
    void authenticatedHostSuppliesInputWhileTheExecutionQueueIsFull(){
        Host h;a::ApiOptions options;options.workingDirectory=h.workspace;options.stateDirectory=h.root.join("api");options.engine=h.options;options.engine.sessionsDirectory.clear();options.maxConcurrentRequests=1;options.maxQueuedRequests=0;options.procedures.intercept={"decision_input","decision"};
        std::string auth(48,'a'),other(48,'b');options.clientTokens={{"app",auth},{"other",other}};a::Api api(h.model,h.registry,h.policy,options);
        auto rpc=[&](std::string method,ii::json::Object p,std::string credential){return api.dispatch(method,p,credential).result.get().object();};
        auto sid=rpc("agent.sessions.create",{{"model","local"}},auth)["session_id"].text();auto handle=api.dispatch("agent.run",{{"session_id",sid},{"prompt","work"}},auth);
        auto waiting=[&](std::string kind){ii::json::Object found;for(const auto& v:rpc("agent.procedures.list",{{"session_id",sid}},auth)["procedures"].array())if(v.object()["kind"]==kind&&v.object()["phase"]=="waiting")found=v.object();return found;};
        ii::json::Object pending;CTEST_WAIT_VERIFY(!(pending=waiting("decision_input")).empty(),3000);
        CTEST_THROWS(Error,rpc("agent.procedures.respond",{{"procedure_id",pending["procedure_id"]},{"response",ii::json::Object{{"action","continue"}}}},other));
        auto respond=[&](ii::json::Object step,ii::json::Object response){return rpc("agent.procedures.respond",{{"procedure_id",step["procedure_id"]},{"response",response}},auth);};
        auto output=ii::json::Object{{"value_unit","USD"},{"estimates",ii::json::Array{ii::json::Object{{"candidate_id","run"},{"success_gain","100"},{"failure_loss","10"},{"cost","1"},{"success_probability","0.9"}}}},{"evidence",ii::json::Array{}}};
        CTEST_COMPARE(respond(pending,{{"action","replace"},{"output",output}})["accepted"],true);
        CTEST_WAIT_VERIFY(!(pending=waiting("decision")).empty(),3000);
        CTEST_THROWS(Error,respond(pending,{{"action","replace"},{"output",ii::json::Object{{"action","execute"}}}}));respond(pending,{{"action","continue"}});
        // The next-turn run assessment receives the same trusted profile again.
        CTEST_WAIT_VERIFY(!(pending=waiting("decision_input")).empty(),3000);respond(pending,{{"action","replace"},{"output",output}});
        CTEST_WAIT_VERIFY(!(pending=waiting("decision")).empty(),3000);respond(pending,{{"action","continue"}});
        CTEST_CHECK(handle.result.wait_for(3s)==std::future_status::ready);CTEST_COMPARE(handle.result.get().object()["status"],"completed");CTEST_COMPARE(h.model->calls.load(),1);
    }
    void childInheritsTheHostValuePolicyAndReturnsDeferred(){
        Host h;h.profitableRun();h.options.decision.profiles.push_back({"Agent",100,1,1,0.9L});
        h.options.decision.inputs=[](const a::DecisionRequest& r){a::DecisionInput in{"USD"};for(const auto& c:r.candidates)in.estimates.push_back({c.id,100,1,1,r.agentId.empty()?0.9L:0.1L});return in;};
        a::SubagentOptions config;config.stateDirectory=h.root.join("agents");config.workingDirectory=h.workspace;auto children=std::make_shared<a::Subagents>(h.model,h.registry,h.policy,h.options,config);a::Subagents::attach(h.options,children);
        a::Engine engine(h.model,h.registry,h.policy,h.options);auto s=engine.createSession("local",h.workspace);auto output=engine.runSubagentTool(s.id,"Agent",{{"prompt","child work"}});
        CTEST_COMPARE(output.data["status"],"deferred");CTEST_COMPARE(h.model->calls.load(),0);CTEST_COMPARE(children->list(s.id).size(),1);
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    DecisionEngineTests tests;
    runner.run("defaultMissingEconomicsDefersBeforeModelOrHooks", [&] { tests.defaultMissingEconomicsDefersBeforeModelOrHooks(); });
    runner.run("lowRunProbabilityAndLowRunValueDoNotGenerate", [&] { tests.lowRunProbabilityAndLowRunValueDoNotGenerate(); });
    runner.run("mostValuableToolExecutesOnceAndOtherCallsAreClosed", [&] { tests.mostValuableToolExecutesOnceAndOtherCallsAreClosed(); });
    runner.run("lowToolValueEndsWithDeferredWithoutRepeatingInference", [&] { tests.lowToolValueEndsWithDeferredWithoutRepeatingInference(); });
    runner.run("standaloneToolDefersBeforeAnyToolHook", [&] { tests.standaloneToolDefersBeforeAnyToolHook(); });
    runner.run("changedHookArgumentsInvalidateTheDecisionReceipt", [&] { tests.changedHookArgumentsInvalidateTheDecisionReceipt(); });
    runner.run("authenticatedHostSuppliesInputWhileTheExecutionQueueIsFull", [&] { tests.authenticatedHostSuppliesInputWhileTheExecutionQueueIsFull(); });
    runner.run("childInheritsTheHostValuePolicyAndReturnsDeferred", [&] { tests.childInheritsTheHostValuePolicyAndReturnsDeferred(); });
    return runner.result();
}
