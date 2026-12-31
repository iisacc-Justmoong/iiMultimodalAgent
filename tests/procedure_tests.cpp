#include "NativeFixture.h"
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <memory>
#include "iiMultimodalAgent/agent/Api.h"
#include "iiMultimodalAgent/agent/Procedures.h"
#include "EventWait.h"
#include <atomic>
#include <chrono>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
class Model final : public a::Model {
public:
    std::function<a::ModelReply(const a::ModelRequest&,const CancellationToken&)> next;
    a::ModelReply generate(const a::ModelRequest& r,const CancellationToken& t,const TextCallback&) override { return next(r,t); }
};
ii::json::Object schema() {return {{"type","object"},{"properties",ii::json::Object{{"value",ii::json::Object{{"type","integer"}}}}},{"required",ii::json::Array{"value"}},{"additionalProperties",false}};}
struct Host {
    agent_ctest::Workspace root;
    std::string workspace=root.join("workspace");
    std::shared_ptr<Model> model=std::make_shared<Model>();
    std::shared_ptr<a::ToolRegistry> tools=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::PermissionPolicy> policy=std::make_shared<a::RulePolicy>();
    a::EngineOptions options{.decision={.enabled=false}};
    Host(){iiFileProvider::fsio::ensureDirectory(workspace);options.sessionsDirectory=root.join("sessions");options.projectContext.enabled=false;options.compaction.automatic=false;}
};
}
class ProcedureTests final {
public:
    void hostChangesModelReturnBeforeDispatch() {
        Host h;int executed=0;
        a::Tool tool;tool.definition={"echo","echo",schema(),schema(),true,true};
        tool.execute=[&](const auto& args,const auto&){++executed;return a::ToolResult{"observed",args};};h.tools->add(tool);
        h.options.procedures=std::make_shared<a::Procedures>(a::ProcedureOptions{},[](const ii::json::Object& step,const auto&){
            a::ProcedureResponse response;
            if(step["kind"]=="model"&&!step["output"].object()["tool_calls"].array().empty()) {
                response.action=a::ProcedureAction::Replace;
                response.output={{"text",""},{"tool_calls",ii::json::Array{ii::json::Object{{"id","host-call"},{"name","echo"},{"arguments",ii::json::Object{{"value",7}}}}}}};
            }
            return response;
        });
        h.model->next=[](const auto& r,const auto&){if(r.messages.back().role==a::MessageRole::Tool)return a::ModelReply{std::to_string(r.messages.back().data["value"].int32())};return a::ModelReply{{},{{"model-call","echo",{{"value",1}}}}};};
        a::Engine engine(h.model,h.tools,h.policy,h.options);auto session=engine.createSession("local",h.workspace);
        std::vector<ii::json::Object> events;auto result=engine.run({session.id,"work"},[&](const auto& event){if(event.kind==a::EventKind::Procedure)events.push_back(event.data);}).result.get();
        CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_COMPARE(result.text,"7");CTEST_COMPARE(executed,1);
        CTEST_CHECK(!events.empty());CTEST_COMPARE(events.front()["kind"],"run");CTEST_COMPARE(events.front()["phase"],"started");
        CTEST_COMPARE(events.front()["controllable"],false);
        CTEST_THROWS(Error,engine.respondProcedure(events.front()["procedure_id"].text(),{{"action","cancel"}}));
        bool replaced=false;for(const auto& step:events)if(step["kind"]=="model"&&step["phase"]=="completed"&&step["action"]=="replace")replaced=true;
        CTEST_CHECK(replaced);CTEST_CHECK(h.options.procedures->list(session.id)["procedures"].array().size()>=6);
    }
    void remoteReturnControlWorksWhileApiQueueIsFull() {
        Host h;a::ApiOptions options{.engine={.decision={.enabled=false}}};options.workingDirectory=h.workspace;options.stateDirectory=h.root.join("api");
        const std::string token(48,'a'),other(48,'b');options.clientTokens={{"first",token},{"second",other}};
        options.maxConcurrentRequests=1;options.maxQueuedRequests=0;options.engine=h.options;options.engine.sessionsDirectory.clear();options.procedures.intercept={"model"};
        h.model->next=[](const auto&,const auto&){return a::ModelReply{"original"};};
        a::Api api(h.model,h.tools,h.policy,options);
        auto call=[&](std::string method,ii::json::Object input,std::string auth){return api.dispatch(method,input,auth).result.get().object();};
        CTEST_COMPARE(call("agent.info",{},token)["procedures"].object()["intercept"].array(),ii::json::Array{"model"});
        const auto sid=call("agent.sessions.create",{{"model","local"}},token)["session_id"].text();
        auto run=api.dispatch("agent.run",{{"session_id",sid},{"prompt","work"}},token);
        ii::json::Object pending;
        CTEST_WAIT_VERIFY(([&]{auto list=call("agent.procedures.list",{{"session_id",sid}},token);for(const auto& v:list["procedures"].array())if(v.object()["phase"]=="waiting"){pending=v.object();return true;}return false;})(),3000);
        CTEST_CHECK(api.isControlMethod("agent.procedures.respond"));
        CTEST_THROWS(Error,call("agent.procedures.list",{{"session_id",sid}},other));
        const auto pid=pending["procedure_id"].text();
        CTEST_THROWS(Error,call("agent.procedures.respond",{{"procedure_id",pid},{"response",ii::json::Object{{"action","replace"},{"output",ii::json::Object{{"text",4}}}}}},token));
        const ii::json::Object response{{"action","replace"},{"output",ii::json::Object{{"text","host answer"},{"tool_calls",ii::json::Array{}}}}};
        CTEST_COMPARE(call("agent.procedures.respond",{{"procedure_id",pid},{"response",response}},token)["accepted"],true);
        CTEST_COMPARE(call("agent.procedures.respond",{{"procedure_id",pid},{"response",response}},token)["replayed"],true);
        CTEST_THROWS(Error,call("agent.procedures.respond",{{"procedure_id",pid},{"response",ii::json::Object{{"action","cancel"}}}},token));
        CTEST_CHECK(run.result.wait_for(3s)==std::future_status::ready);CTEST_COMPARE(run.result.get().object()["text"],"host answer");
    }
    void replacedToolDataMustSatisfyOutputSchema() {
        Host h;a::Tool tool;tool.definition={"echo","echo",schema(),schema(),true,true};tool.execute=[](const auto& args,const auto&){return a::ToolResult{"real",args};};h.tools->add(tool);
        h.options.procedures=std::make_shared<a::Procedures>(a::ProcedureOptions{},[](const ii::json::Object& step,const auto&){
            a::ProcedureResponse response;if(step["kind"]=="tool"){response.action=a::ProcedureAction::Replace;response.output={{"text","forged"},{"data",ii::json::Object{{"value","wrong type"}}},{"is_error",false}};}return response;
        });
        h.model->next=[](const auto&,const auto&){return a::ModelReply{{},{{"call","echo",{{"value",1}}}}};};
        a::Engine engine(h.model,h.tools,h.policy,h.options);auto session=engine.createSession("local",h.workspace);
        auto result=engine.run({session.id,"work"}).result.get();CTEST_COMPARE(result.status,a::RunStatus::Failed);
        const auto messages=engine.session(session.id).messages;CTEST_CHECK(messages.back().isError);
    }
    void toolReplacementChangesNextModelObservationWithoutRepeatingExecution() {
        Host h;int executions=0;a::Tool tool;tool.definition={"echo","echo",schema(),schema(),true,true};
        tool.execute=[&](const auto& args,const auto&){++executions;a::ToolResult result{"native",args};result.metadata={{"native_marker",true}};return result;};h.tools->add(tool);
        h.options.procedures=std::make_shared<a::Procedures>(a::ProcedureOptions{},[](const ii::json::Object& step,const auto&){
            return step["kind"]=="tool"?a::ProcedureResponse{a::ProcedureAction::Replace,{{"text","host result"},{"data",ii::json::Object{{"value",22}}},{"is_error",false}}}:a::ProcedureResponse{};
        });
        h.model->next=[](const auto& request,const auto&){return request.messages.back().role==a::MessageRole::Tool?a::ModelReply{std::to_string(request.messages.back().data["value"].int32())}:a::ModelReply{{},{{"call","echo",{{"value",1}}}}};};
        a::Engine engine(h.model,h.tools,h.policy,h.options);const auto sid=engine.createSession("local",h.workspace).id;
        CTEST_COMPARE(engine.run({sid,"work"}).result.get().text,"22");CTEST_COMPARE(executions,1);
        bool marker=false;for(const auto& message:engine.session(sid).messages)if(message.role==a::MessageRole::Tool)marker=message.metadata["native_marker"].flag();CTEST_CHECK(marker);
    }
    void duplicateChildRequestReusesOneExecutionAndSurvivesRestart() {
        Host h;std::atomic_int calls=0;h.model->next=[&](const auto&,const auto&){++calls;return a::ModelReply{"child result"};};
        a::SessionStore store(h.options.sessionsDirectory);const auto parent=store.create("local","",h.workspace);
        a::ToolContext context{parent.id,"parent-run",h.workspace};context.sessionSnapshot=std::make_shared<a::Session>(parent);
        a::SubagentOptions options;options.workingDirectory=h.workspace;options.stateDirectory=h.root.join("children");
        const ii::json::Object args{{"prompt","one task"},{"idempotency_key","job-1"}};std::string child;
        {a::Subagents agents(h.model,h.tools,h.policy,h.options,options);auto first=agents.run(context,args);auto repeated=agents.run(context,args);
         CTEST_COMPARE(calls.load(),1);child=first.data["agentId"].text();CTEST_COMPARE(repeated.data["agentId"].text(),child);CTEST_COMPARE(repeated.data["reused"],true);
         CTEST_THROWS(Error,agents.run(context,{{"prompt","different task"},{"idempotency_key","job-1"}}));}
        a::Subagents agents(h.model,h.tools,h.policy,h.options,options);auto repeated=agents.run(context,args);CTEST_COMPARE(calls.load(),1);CTEST_COMPARE(repeated.data["agentId"].text(),child);
        auto automatic=agents.run(context,{{"prompt","automatic task"}});auto duplicate=agents.run(context,{{"prompt","automatic task"}});CTEST_COMPARE(calls.load(),2);CTEST_COMPARE(duplicate.data["agentId"],automatic.data["agentId"]);
        context.runId="next-run";agents.run(context,{{"prompt","automatic task"}});CTEST_COMPARE(calls.load(),3);
    }
    void pendingCancellationTimeoutAndCompletionReplacementAreVisible() {
        for(bool cancel:{false,true}){
            Host h;a::ProcedureOptions options;options.intercept={"model"};options.timeoutMs=50;
            h.options.procedures=std::make_shared<a::Procedures>(options);h.model->next=[](const auto&,const auto&){return a::ModelReply{"candidate"};};
            a::Engine engine(h.model,h.tools,h.policy,h.options);const auto sid=engine.createSession("local",h.workspace).id;
            auto run=engine.run({sid,"work"},[&](const auto& event){if(cancel&&event.kind==a::EventKind::Procedure&&event.data["phase"]=="waiting")engine.respondProcedure(event.data["procedure_id"].text(),{{"action","cancel"},{"reason","host stop"}});});
            const auto result=run.result.get();CTEST_COMPARE(result.errorCode,cancel?ErrorCode::Cancelled:ErrorCode::Timeout);
            bool found=false;for(const auto& value:engine.procedures(sid)["procedures"].array())if(value.object()["kind"]=="model")found=value.object()["phase"]==(cancel?"cancelled":"expired");CTEST_CHECK(found);
        }
        Host h;h.options.procedures=std::make_shared<a::Procedures>(a::ProcedureOptions{},[](const ii::json::Object& step,const auto&){
            return step["kind"]=="completion"?a::ProcedureResponse{a::ProcedureAction::Replace,{{"text","host final"}}}:a::ProcedureResponse{};
        });h.model->next=[](const auto&,const auto&){return a::ModelReply{"candidate"};};
        a::Engine engine(h.model,h.tools,h.policy,h.options);const auto sid=engine.createSession("local",h.workspace).id;
        CTEST_COMPARE(engine.run({sid,"work"}).result.get().text,"host final");CTEST_COMPARE(engine.session(sid).messages.back().text,"host final");
    }
    void parentControlsPendingChildAndDuplicateDoesNotConsumeAnotherSlot() {
        Host h;std::atomic_int calls=0;h.model->next=[&](const auto&,const auto&){++calls;return a::ModelReply{"child candidate"};};
        a::ProcedureOptions config;config.intercept={"model"};h.options.procedures=std::make_shared<a::Procedures>(config);
        a::SessionStore store(h.options.sessionsDirectory);const auto parent=store.create("local","",h.workspace);
        a::ToolContext context{parent.id,"parent-run",h.workspace};context.sessionSnapshot=std::make_shared<a::Session>(parent);context.procedures=h.options.procedures;
        a::ProcedureScope parentStep("run",context);context.procedureId=parentStep.id();
        a::SubagentOptions options;options.workingDirectory=h.workspace;options.stateDirectory=h.root.join("children");options.maxConcurrent=1;
        a::Subagents agents(h.model,h.tools,h.policy,h.options,options);
        const ii::json::Object args{{"prompt","delegated task"},{"run_in_background",true}};
        const auto first=agents.run(context,args);ii::json::Object pending;
        CTEST_WAIT_VERIFY(([&]{for(const auto& value:h.options.procedures->list(parent.id)["procedures"].array())if(value.object()["phase"]=="waiting"){pending=value.object();return true;}return false;})(),3000);
        CTEST_COMPARE(pending["agent_id"],first.data["agentId"]);CTEST_CHECK(pending["session_id"]!=parent.id);
        CTEST_COMPARE(pending["owner_session_id"],parent.id);
        bool linked=false;for(const auto& value:h.options.procedures->list(parent.id)["procedures"].array())if(value.object()["kind"]=="run"&&value.object()["agent_id"]==first.data["agentId"])linked=value.object()["parent_procedure_id"]==parentStep.id();CTEST_CHECK(linked);
        const auto repeated=agents.run(context,args);CTEST_COMPARE(repeated.data["agentId"],first.data["agentId"]);CTEST_COMPARE(repeated.data["reused"],true);CTEST_COMPARE(repeated.data["finished"],false);CTEST_COMPARE(calls.load(),1);
        const auto pid=pending["procedure_id"].text();
        CTEST_THROWS(Error,h.options.procedures->respond(pid,{{"action","continue"}},"other-owner"));
        h.options.procedures->respond(pid,{{"action","replace"},{"output",ii::json::Object{{"text","parent-controlled child"},{"tool_calls",ii::json::Array{}}}}},parent.id);
        const auto result=agents.output(parent.id,first.data["agentId"].text(),true,3000);CTEST_COMPARE(result["result"].object()["text"],"parent-controlled child");
        const auto receipt=agents.run(context,args);CTEST_COMPARE(receipt.data["finished"],true);CTEST_COMPARE(calls.load(),1);
        agents.run(context,{{"prompt","intentional resume"},{"resume",first.data["agentId"]},{"run_in_background",true}});
        ii::json::Object resumed;
        CTEST_WAIT_VERIFY(([&]{for(const auto& value:h.options.procedures->list(parent.id)["procedures"].array())if(value.object()["phase"]=="waiting"){resumed=value.object();return true;}return false;})(),3000);
        const auto originalReceipt=agents.run(context,args);CTEST_COMPARE(originalReceipt.data["finished"],true);CTEST_COMPARE(originalReceipt.data["execution_phase"],"running");
        CTEST_COMPARE(originalReceipt.data["result"].object()["text"],"parent-controlled child");
        h.options.procedures->respond(resumed["procedure_id"].text(),{{"action","cancel"}},parent.id);
        CTEST_COMPARE(agents.output(parent.id,first.data["agentId"].text(),true,3000)["status"],"cancelled");parentStep.returned({{"finished",true}});
    }
    void initialReceiptRemainsStableAfterIntentionalResume() {
        Host h;h.model->next=[](const auto& request,const auto&){return a::ModelReply{request.messages.back().text};};
        a::SessionStore store(h.options.sessionsDirectory);const auto parent=store.create("local","",h.workspace);
        a::ToolContext context{parent.id,"parent-run",h.workspace};context.sessionSnapshot=std::make_shared<a::Session>(parent);
        a::SubagentOptions options;options.workingDirectory=h.workspace;options.stateDirectory=h.root.join("children");
        a::Subagents agents(h.model,h.tools,h.policy,h.options,options);const ii::json::Object args{{"prompt","first result"},{"idempotency_key","stable"}};
        const auto first=agents.run(context,args);const auto resumed=agents.run(context,{{"prompt","resumed result"},{"resume",first.data["agentId"]}});
        CTEST_COMPARE(resumed.data["result"].object()["text"],"resumed result");
        CTEST_COMPARE(agents.run(context,args).data["result"].object()["text"],"first result");
    }
    void completedRecordsAreEvictedWithinPagingAndMemoryLimits() {
        a::ProcedureOptions config;config.maxRecords=8;config.maxRecordBytes=8192;config.maxBytes=8192;
        a::ToolContext context{"owner","run"};context.procedures=std::make_shared<a::Procedures>(config);
        for(int i=0;i<12;++i){a::ProcedureScope step("input",context);step.returned({{"text",std::string(512,'a')}});}
        const auto page=context.procedures->list("owner");const auto records=page["procedures"].array();CTEST_CHECK(!records.empty());CTEST_CHECK(records.size()<12);
        CTEST_CHECK(ii::json::serialize(page).size()<=config.maxRecordBytes);
        for(const auto& record:records)CTEST_COMPARE(record.object()["phase"],"completed");
        CTEST_CHECK(context.procedures->list("owner",page["next_cursor"].integer())["procedures"].array().empty());
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    ProcedureTests tests;
    runner.run("hostChangesModelReturnBeforeDispatch", [&] { tests.hostChangesModelReturnBeforeDispatch(); });
    runner.run("remoteReturnControlWorksWhileApiQueueIsFull", [&] { tests.remoteReturnControlWorksWhileApiQueueIsFull(); });
    runner.run("replacedToolDataMustSatisfyOutputSchema", [&] { tests.replacedToolDataMustSatisfyOutputSchema(); });
    runner.run("toolReplacementChangesNextModelObservationWithoutRepeatingExecution", [&] { tests.toolReplacementChangesNextModelObservationWithoutRepeatingExecution(); });
    runner.run("duplicateChildRequestReusesOneExecutionAndSurvivesRestart", [&] { tests.duplicateChildRequestReusesOneExecutionAndSurvivesRestart(); });
    runner.run("pendingCancellationTimeoutAndCompletionReplacementAreVisible", [&] { tests.pendingCancellationTimeoutAndCompletionReplacementAreVisible(); });
    runner.run("parentControlsPendingChildAndDuplicateDoesNotConsumeAnotherSlot", [&] { tests.parentControlsPendingChildAndDuplicateDoesNotConsumeAnotherSlot(); });
    runner.run("initialReceiptRemainsStableAfterIntentionalResume", [&] { tests.initialReceiptRemainsStableAfterIntentionalResume(); });
    runner.run("completedRecordsAreEvictedWithinPagingAndMemoryLimits", [&] { tests.completedRecordsAreEvictedWithinPagingAndMemoryLimits(); });
    return runner.result();
}
