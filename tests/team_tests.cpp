#include <iostream>
#include <AgentText.h>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <map>
#include <chrono>
#include <memory>
#include <AgentFiles.h>
#include "native_link.h"
#include <iiMultimodalAgent/agent/Teams.h>
#include <iiMultimodalAgent/agent/Subagents.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <thread>
#include <atomic>
#include <mutex>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
class FunctionModel final:public a::Model {
public:
    std::function<a::ModelReply(const a::ModelRequest&,const CancellationToken&)> reply;
    a::ModelReply generate(const a::ModelRequest& r,const CancellationToken& t,const TextCallback&)override{return reply(r,t);}
};
class ReplyModel final : public a::Model {
public:
    a::ModelReply generate(const a::ModelRequest& r,const CancellationToken&,const TextCallback&) override {
        if(r.messages.back().role==a::MessageRole::Tool)return {"done",{}};
        const auto prompt=r.messages.back().text;
        if(prompt.contains("shutdown_request")) {
            // Shutdown tests use trusted host stop; protocol decisions are tested separately.
            return {"request observed",{}};
        }
        return {{},{{"message-"+std::to_string(r.messages.size()),"SendMessage",{
            {"to","team-lead"},{"summary","Member completed the requested observation"},{"message","MEMBER_REPLY"}}}}};
    }
};
struct Fixture {
    agent_ctest::Workspace root;
    std::string work=root.join("work"),state=root.join("sessions");
    std::shared_ptr<a::ToolRegistry> registry=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::RulePolicy> policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    a::EngineOptions options{.decision={.enabled=false}};
    std::shared_ptr<a::Teams> teams;
    std::unique_ptr<a::Engine> engine;
    Fixture(std::shared_ptr<a::Model> model=std::make_shared<ReplyModel>(),std::function<void(a::TeamsOptions&)> configure={},std::function<void(a::EngineOptions&)> configureEngine={}){
        if(!iiFileProvider::fsio::ensureDirectory(work))throw std::runtime_error("fixture workspace");
        a::registerWorkspaceTools(*registry,work);options.sessionsDirectory=state;
        options.skills.enabled=false;options.projectContext.enabled=false;options.toolSearch.enabled=false;
        options.compaction.automatic=false;options.taskToolsEnabled=true;
        if(configureEngine)configureEngine(options);
        a::TeamsOptions config;config.workingDirectory=work;config.autoClaimTasks=false;
        if(configure)configure(config);
        teams=std::make_shared<a::Teams>(model,registry,policy,options,config);
        a::Teams::attach(options,teams);engine=std::make_unique<a::Engine>(model,registry,policy,options);
    }
    ~Fixture(){engine.reset();if(teams)teams->close();}
    a::ToolContext owner(){const auto session=engine->createSession("fixture",work);return {session.id,{},work};}
};
}
class TeamTests {
public:
    void messageSchemaPreservesConditionalSummary(const ii::json::Object& args, bool valid){
        Fixture f;a::ToolRegistry schema;
        for(const auto& tool:f.options.additionalTools)if(tool.definition.name=="SendMessage")schema.add(tool);
        if(valid)schema.validateInput("SendMessage",args);
        else CTEST_THROWS(Error,schema.validateInput("SendMessage",args));
    }
    void teammateSchemaTracksOnlyItsPendingShutdown(){
        auto model=std::make_shared<FunctionModel>();std::mutex mutex;
        std::map<std::string,a::ToolDefinition> observed;std::vector<std::string> requests;std::atomic_bool release=false;
        model->reply=[&](const a::ModelRequest& r,const CancellationToken& token)->a::ModelReply{
            const auto text=r.messages.back().text;
            const auto envelope=ii::json::read_document(text.substr(text.find('{'))).value_or(ii::json::Item{}).object();
            const auto body=envelope["message"];const auto request=body.object()["request_id"].text();
            const auto label=r.messages.back().role==a::MessageRole::Tool?std::string("after-decline"):body.is_object()?request:body.text();
            {std::lock_guard lock(mutex);for(const auto& tool:r.tools)if(tool.name=="SendMessage")observed[label]=tool;
                if(body.is_object())requests.push_back(request);}
            if(body.is_object()){
                while(!release.load()){token.throwIfCancelled();std::this_thread::sleep_for(std::chrono::milliseconds(1));}
                return {{},{{"decline-"+request,"SendMessage",{{"to","team-lead"},{"message",ii::json::Object{{"type","shutdown_response"},{"request_id",request},{"approve",false},{"reason","Still working"}}}}}}};
            }
            return {"ready",{}};
        };
        Fixture f(model);const auto leader=f.owner();f.teams->create(leader,{{"team_name","scoped-protocol"}});
        f.teams->spawn(leader,{{"name","worker"},{"prompt","worker"}});
        f.teams->spawn(leader,{{"name","peer"},{"prompt","peer"}});
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        auto schema=[&](const std::string& label){std::lock_guard lock(mutex);return agent_text::lookup(observed,label);};
        auto valid=[](const a::ToolDefinition& definition,const ii::json::Object& args){
            a::ToolRegistry registry;a::Tool tool;tool.definition=definition;tool.execute=[](const auto&,const auto&){return a::ToolResult{};};
            registry.add(tool);try{registry.validateInput("SendMessage",args);return true;}catch(const Error&){return false;}
        };
        const ii::json::Object plain{{"to","team-lead"},{"message","{\"type\":\"shutdown_request\"}"},{"summary","Literal JSON text"}};
        const ii::json::Object initiate{{"to","peer"},{"message",ii::json::Object{{"type","shutdown_request"}}}};
        auto response=[](const std::string& id){return ii::json::Object{{"to","team-lead"},{"message",ii::json::Object{{"type","shutdown_response"},{"request_id",id},{"approve",true}}}};};
        CTEST_CHECK(valid(schema("worker"),plain));CTEST_CHECK(!valid(schema("worker"),initiate));
        CTEST_CHECK(!valid(schema("worker"),response("invented")));
        f.teams->send(leader,{{"to","worker"},{"summary","Literal protocol text"},{"message",plain["message"]}});
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        CTEST_CHECK(!valid(schema(plain["message"].text()),response("invented")));
        const auto sent=f.teams->send(leader,{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"}}}});
        const auto request=sent.data["messages"].array().front().object()["message"].object()["request_id"].text();
        CTEST_WAIT_VERIFY(!schema(request).name.empty(),5000);
        CTEST_CHECK(valid(schema(request),plain));CTEST_CHECK(valid(schema(request),response(request)));
        CTEST_CHECK(!valid(schema(request),initiate));CTEST_CHECK(!valid(schema(request),response("other-request")));
        auto wrongTarget=response(request);wrongTarget["to"]="peer";CTEST_CHECK(!valid(schema(request),wrongTarget));
        auto decline=response(request);auto body=decline["message"].object();body["approve"]=false;decline["message"]=body;
        CTEST_CHECK(!valid(schema(request),decline));body["reason"]="Still working";decline["message"]=body;CTEST_CHECK(valid(schema(request),decline));
        body.erase("request_id");decline["message"]=body;CTEST_CHECK(!valid(schema(request),decline));
        f.teams->send(leader,{{"to","peer"},{"summary","Check peer isolation"},{"message","peer-during-shutdown"}});
        CTEST_WAIT_VERIFY(!schema("peer-during-shutdown").name.empty(),5000);
        CTEST_CHECK(!valid(schema("peer-during-shutdown"),response(request)));
        release=true;CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        CTEST_CHECK(!valid(schema("after-decline"),response(request)));
        const auto status=f.teams->status(leader.sessionId);
        for(const auto& value:status["team"].object()["members"].array())if(value.object()["name"]=="worker")
            CTEST_CHECK_MESSAGE(!value.object().contains("shutdown_request_id"),ii::json::serialize(status).data());
        const auto again=f.teams->send(leader,{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"}}}});
        const auto next=again.data["messages"].array().front().object()["message"].object()["request_id"].text();
        CTEST_CHECK(next!=request);CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        CTEST_CHECK(valid(schema(next),response(next)));CTEST_CHECK(!valid(schema(next),response(request)));
        CTEST_COMPARE(requests.size(),2);
    }
    void directTeamCallsUseTheAdvertisedProvider(){
        auto model=std::make_shared<ReplyModel>();Fixture f(model);f.engine.reset();a::Tool send;
        for(std::ptrdiff_t i=f.options.additionalTools.size();i-->0;)if(f.options.additionalTools[i].definition.name=="SendMessage"){send=std::move(f.options.additionalTools[i]);f.options.additionalTools.erase(f.options.additionalTools.begin()+i);}
        CTEST_CHECK(!send.definition.name.empty());
        f.options.additionalToolsProvider=[send,previous=f.options.additionalToolsProvider]{auto tools=previous();tools.push_back(send);return tools;};
        f.engine=std::make_unique<a::Engine>(model,f.registry,f.policy,f.options);
        const auto leader=f.owner();f.teams->create(leader,{{"team_name","provider"}});
        const auto result=f.engine->runTeamTool(leader.sessionId,"SendMessage",{{"to","team-lead"},{"message","observed"},{"summary","Live provider"}});
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(result.data["success"].flag());
    }
    void rejectedShutdownResponseDoesNotInventPendingRequest(){
        Fixture f;const auto leader=f.owner();f.teams->create(leader,{{"team_name","rejected-response"}});
        const auto member=f.teams->spawn(leader,{{"name","worker"},{"prompt","Be ready"}}).data["session_id"].text();
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        CTEST_THROWS(Error,f.teams->send({member,{},f.work},{{"to","team-lead"},
            {"message",ii::json::Object{{"type","shutdown_response"},{"request_id","invented"},{"approve",true}}}}));
        const auto status=f.teams->status(leader.sessionId);
        for(const auto& value:status["team"].object()["members"].array())if(value.object()["name"]=="worker")
            CTEST_CHECK_MESSAGE(!value.object().contains("shutdown_request_id"),"Rejected response must not create a pending request");
        const auto sent=f.teams->send(leader,{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"}}}});
        CTEST_CHECK(!sent.isError);CTEST_CHECK(sent.data["success"].flag());
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
    }
    void automaticClaimsRespectHostOptOut(bool autoClaim, bool taskTools){
        std::atomic_int calls=0;auto model=std::make_shared<FunctionModel>();
        model->reply=[&](const auto&,const auto&)->a::ModelReply{++calls;return {"done",{}};};
        Fixture f(model,[&](auto& options){options.autoClaimTasks=autoClaim;},[&](auto& options){options.taskToolsEnabled=taskTools;});
        const auto leader=f.owner();f.teams->create(leader,{{"team_name","disabled"}});const auto board=f.teams->taskList(leader.sessionId);
        const auto id=f.teams->taskStore()->execute(board,"TaskCreate",{{"subject","Do not claim"},{"description","Must remain unowned"}}).data["task"].object()["id"].text();
        f.teams->spawn(leader,{{"name","worker"},{"prompt","Be ready"}});CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());agent_ctest::processFor(1100);
        const auto task=f.teams->taskStore()->execute(board,"TaskGet",{{"taskId",id}}).data["task"].object();
        CTEST_COMPARE(task["status"],"pending");CTEST_COMPARE(task["owner"],"");CTEST_COMPARE(calls.load(),1);
        CTEST_CHECK(!f.teams->status(leader.sessionId)["team"].object()["auto_task_claim_enabled"].flag());
    }
    void undeliverableClaimRetainsIntentAndDoesNotRunOrClaimAgain(){
        std::atomic_int calls=0;auto model=std::make_shared<FunctionModel>();model->reply=[&](const auto&,const auto&)->a::ModelReply{++calls;return {"ready",{}};};
        Fixture f(model,[](auto& options){options.autoClaimTasks=true;},[](auto& options){options.inputQueue.maxBytes=1024;options.inputQueue.maxTextCharacters=4096;});
        const auto leader=f.owner();const auto created=f.teams->create(leader,{{"team_name","delivery-limit"}});
        f.teams->spawn(leader,{{"name","worker"},{"prompt","Wait for a task"}});CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        for(const auto& v:f.teams->status(leader.sessionId)["team"].object()["members"].array())CTEST_CHECK(!v.object()["task_claim_pending"].flag());
        const auto board=f.teams->taskList(leader.sessionId);const auto task=f.teams->taskStore()->execute(board,"TaskCreate",{{"subject","Larger than queue byte capacity"},{"description",std::string(2000,'x')}}).data["task"].object()["id"].text();
        auto member=[&]{for(const auto& v:f.teams->status(leader.sessionId)["team"].object()["members"].array())if(v.object()["name"]=="worker")return v.object();return ii::json::Object{};};
        CTEST_WAIT_VERIFY(member()["task_claim_pending"].flag(),5000);
        CTEST_CHECK(!member().contains("task_claim"));CTEST_CHECK_MESSAGE(!member()["task_claim_error"].text().empty(),ii::json::serialize(member()).data());
        const auto current=f.teams->taskStore()->execute(board,"TaskGet",{{"taskId",task}}).data["task"].object();
        CTEST_COMPARE(current["status"],"in_progress");CTEST_COMPARE(current["owner"],"worker");
        const auto revision=f.teams->taskStore()->snapshot(board)["revision"].number();agent_ctest::processFor(1100);CTEST_COMPARE(calls.load(),1);
        CTEST_COMPARE(f.teams->taskStore()->snapshot(board)["revision"].number(),revision);
        iiFileProvider::native::Device record(false); const auto recordPathForIO=iiFileProvider::fsio::path(created.data["team_file_path"].text());CTEST_CHECK(agent_files::openRead(record,recordPathForIO));const auto stored=ii::json::read_document(agent_files::read(record,record.size())).value_or(ii::json::Item{}).object();record.close();
        ii::json::Object intent;for(const auto& v:stored["members"].array())if(v.object()["name"]=="worker")intent=v.object()["task_claim"].object();
        CTEST_COMPARE(intent["task_id"],task);const auto inputId=intent["message"].object()["id"].text();CTEST_CHECK(!inputId.empty());
        int copies=0;for(const auto& v:stored["messages"].array())if(v.object()["id"]==inputId){++copies;CTEST_CHECK(!v.object()["queued"].flag());}
        CTEST_COMPARE(copies,1);CTEST_CHECK(f.teams->stop(leader.sessionId,"worker")["stopped"].flag());CTEST_CHECK(!f.teams->remove(leader).isError);
    }
    void oversizedAssignmentIsRejectedBeforeClaimAndCanBeCorrected(){
        auto model=std::make_shared<FunctionModel>();model->reply=[](const auto&,const auto&)->a::ModelReply{return {"ready",{}};};
        Fixture f(model,[](auto& options){options.autoClaimTasks=true;},[](auto& options){options.inputQueue.maxTextCharacters=4096;});
        const auto leader=f.owner();f.teams->create(leader,{{"team_name","oversized"}});const auto board=f.teams->taskList(leader.sessionId);
        const auto task=f.teams->taskStore()->execute(board,"TaskCreate",{{"subject","Oversized assignment"},{"description",std::string(4096,'x')}}).data["task"].object()["id"].text();
        f.teams->spawn(leader,{{"name","worker"},{"prompt","Wait for work"}});CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        auto get=[&]{return f.teams->taskStore()->execute(board,"TaskGet",{{"taskId",task}}).data["task"].object();};
        CTEST_COMPARE(get()["status"],"pending");CTEST_COMPARE(get()["owner"],"");
        CTEST_CHECK(ii::json::serialize(f.teams->status(leader.sessionId)).contains("Task assignment exceeds input limit"));
        f.teams->taskStore()->execute(board,"TaskUpdate",{{"taskId",task},{"description","Corrected assignment"}});
        CTEST_WAIT_COMPARE_TIMEOUT(get()["owner"],"worker",5000);CTEST_COMPARE(get()["status"],"in_progress");
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
    }
    void peerSummaryIsLimitedToTheCurrentRun(){
        auto model=std::make_shared<FunctionModel>();model->reply=[](const a::ModelRequest& r,const auto&)->a::ModelReply{
            if(r.messages.back().role!=a::MessageRole::Tool&&r.messages.back().text.contains("send-peer"))return {{},{{"peer-message","SendMessage",{{"to","peer"},{"summary","SHORT_PEER_SUMMARY"},{"message","Private peer message body"}}}}};
            return {"final reply",{}};
        };
        Fixture f(model);const auto leader=f.owner();f.teams->create(leader,{{"team_name","peer-summary"}});
        f.teams->spawn(leader,{{"name","peer"},{"prompt","Be ready"}});CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        f.teams->spawn(leader,{{"name","worker"},{"prompt","send-peer"}});CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        auto notice=[&]{ii::json::Object found;for(const auto& v:f.teams->inbox(leader.sessionId)["messages"].array())if(v.object()["from"]=="worker")found=v.object()["message"].object();return found;};
        CTEST_COMPARE(notice()["summary"],"[to peer] SHORT_PEER_SUMMARY");
        f.teams->send(leader,{{"to","worker"},{"summary","Finish"},{"message","Finish without another message"}});CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        CTEST_CHECK(!notice().contains("summary"));
    }
    void automaticTasksAreClaimedAtStartupAndAfterIdle(){
        auto model=std::make_shared<FunctionModel>();std::shared_ptr<a::TaskStore> tasks;std::string board;std::atomic_int worked=0,userSubmissions=0;std::atomic_bool badInput=false;
        model->reply=[&](const a::ModelRequest& r,const auto&)->a::ModelReply{
            if(r.messages.back().role==a::MessageRole::Tool)return {"done",{}};
            for(const auto& v:tasks->snapshot(board)["tasks"].array()){
                const auto task=v.object();if(task["owner"]=="worker"&&task["status"]=="in_progress"){
                    if(worked.load()>0&&!r.messages.back().text.contains(task["subject"].text()))badInput=true;
                    ++worked;return {{},{{"complete-"+task["id"].text(),"TaskUpdate",{{"taskId",task["id"]},{"status","completed"}}}}};
                }
            }return {"no assigned task",{}};
        };
        Fixture f(model,[](auto& options){options.autoClaimTasks=true;},[&](auto& options){
            options.hooks.push_back([&](const a::HookInput& input,const auto&)->a::HookResult{if(input.kind==a::HookKind::UserPromptSubmit)++userSubmissions;return {};});
        });const auto leader=f.owner();f.teams->create(leader,{{"team_name","automatic"}});
        tasks=f.teams->taskStore();board=f.teams->taskList(leader.sessionId);
        auto make=[&](const std::string& subject){return f.engine->runTaskTool(leader.sessionId,"TaskCreate",{{"subject",subject},{"description","Complete this task"}}).data["task"].object()["id"].text();};
        auto status=[&](const std::string& id){return tasks->execute(board,"TaskGet",{{"taskId",id}}).data["task"].object()["status"].text();};
        const auto first=make("FIRST_AUTO_TASK");f.teams->spawn(leader,{{"name","worker"},{"prompt","Work on the assigned task"}});
        CTEST_WAIT_COMPARE_TIMEOUT(status(first),"completed",5000);CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        const auto second=make("SECOND_AUTO_TASK");CTEST_WAIT_COMPARE_TIMEOUT(status(second),"completed",5000);
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());CTEST_COMPARE(worked.load(),2);CTEST_CHECK(!badInput.load());
        CTEST_COMPARE(userSubmissions.load(),0);
        CTEST_COMPARE(tasks->execute(board,"TaskGet",{{"taskId",second}}).data["task"].object()["owner"],"worker");
    }
    void idleMembersClaimEachEligibleTaskOnceAndRespectDependencies(){
        auto model=std::make_shared<FunctionModel>();std::shared_ptr<a::TaskStore> tasks;std::string board;std::atomic_bool entered=false,release=false;std::mutex mutex;std::vector<std::string> claimed;
        model->reply=[&](const a::ModelRequest& r,const CancellationToken& token)->a::ModelReply{
            if(r.messages.back().role==a::MessageRole::Tool)return {"done",{}};
            const std::string who=r.systemPrompt.contains("teammate first ")?"first":"second";
            for(const auto& v:tasks->snapshot(board)["tasks"].array()){
                const auto t=v.object();if(t["owner"]!=who||t["status"]!="in_progress")continue;
                {std::lock_guard lock(mutex);claimed.push_back(t["id"].text());}
                if(t["subject"]=="ROOT_TASK"){entered=true;while(!release.load()){token.throwIfCancelled();std::this_thread::sleep_for(std::chrono::milliseconds(1));}}
                return {{},{{"complete-"+t["id"].text(),"TaskUpdate",{{"taskId",t["id"]},{"status","completed"}}}}};
            }return {"ready",{}};
        };
        Fixture f(model,[](auto& options){options.autoClaimTasks=true;});const auto leader=f.owner();f.teams->create(leader,{{"team_name","dependencies"}});
        tasks=f.teams->taskStore();board=f.teams->taskList(leader.sessionId);
        auto make=[&](const std::string& subject){return tasks->execute(board,"TaskCreate",{{"subject",subject},{"description","Finish the task"}}).data["task"].object()["id"].text();};
        const auto reserved=make("RESERVED_TASK");tasks->execute(board,"TaskUpdate",{{"taskId",reserved},{"owner","reserved"}});
        const auto done=make("DONE_TASK");tasks->execute(board,"TaskUpdate",{{"taskId",done},{"status","completed"}});
        const auto first=make("ROOT_TASK"),second=make("BLOCKED_TASK");tasks->execute(board,"TaskUpdate",{{"taskId",second},{"addBlockedBy",ii::json::Array{first}}});
        tasks->execute(board,"TaskUpdate",{{"taskId",first},{"owner","setup"}});
        for(const auto& name:{"first","second"})f.teams->spawn(leader,{{"name",name},{"prompt","Wait for tasks"}});
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        tasks->execute(board,"TaskUpdate",{{"taskId",first},{"owner",""}});
        CTEST_WAIT_VERIFY(entered.load(),5000);agent_ctest::processFor(650);
        {std::lock_guard lock(mutex);CTEST_COMPARE(claimed,(std::vector<std::string>{first}));}
        CTEST_COMPARE(tasks->execute(board,"TaskGet",{{"taskId",second}}).data["task"].object()["status"],"pending");
        release=true;
        auto complete=[&]{return tasks->execute(board,"TaskGet",{{"taskId",second}}).data["task"].object()["status"]=="completed";};
        CTEST_WAIT_VERIFY(complete(),5000);CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        {std::lock_guard lock(mutex);CTEST_COMPARE(claimed,(std::vector<std::string>{first,second}));}
        CTEST_COMPARE(tasks->execute(board,"TaskGet",{{"taskId",reserved}}).data["task"].object()["owner"],"reserved");
    }
    void idleNotificationsDoNotCopyTheFinalAnswer(){
        auto model=std::make_shared<FunctionModel>();model->reply=[](const auto&,const auto&)->a::ModelReply{return {"PRIVATE_FINAL_ANSWER",{}};};
        Fixture f(model);const auto leader=f.owner();f.teams->create(leader,{{"team_name","idle-metadata"}});
        f.teams->spawn(leader,{{"name","worker"},{"prompt","Finish without sending a message"}});
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        const auto inbox=f.teams->inbox(leader.sessionId);CTEST_CHECK(!ii::json::serialize(inbox).contains("PRIVATE_FINAL_ANSWER"));
        const auto message=inbox["messages"].array().back().object();CTEST_COMPARE(message["from"],"worker");
        const auto body=message["message"].object();CTEST_COMPARE(body["type"],"idle_notification");CTEST_COMPARE(body["from"],"worker");
        CTEST_COMPARE(body["idleReason"],"available");CTEST_CHECK(!body["timestamp"].text().empty());CTEST_CHECK(!body.contains("result"));
        CTEST_CHECK(!ii::json::serialize(f.engine->queuedInputs(leader.sessionId)).contains("PRIVATE_FINAL_ANSWER"));
        CTEST_CHECK(ii::json::serialize(f.teams->status(leader.sessionId)).contains("PRIVATE_FINAL_ANSWER"));
    }
    void queuedTeamMessagesUseShutdownLeaderAndPeerPriority(){
        auto model=std::make_shared<FunctionModel>();std::atomic_bool entered=false,released=false;std::mutex mutex;std::vector<std::string> seen;
        model->reply=[&](const a::ModelRequest& r,const CancellationToken& token)->a::ModelReply{
            if(r.messages.back().role==a::MessageRole::Tool)return {"done",{}};
            const auto value=r.messages.back().text;const auto envelope=ii::json::read_document(value.substr(value.find('{'))).value_or(ii::json::Item{}).object();
            const auto body=envelope["message"];
            if(body=="peer ready")return {"done",{}};
            if(body=="hold"){entered=true;while(!released.load()){token.throwIfCancelled();std::this_thread::sleep_for(std::chrono::milliseconds(1));}return {"done",{}};}
            if(body.is_object()){
                {std::lock_guard lock(mutex);seen.push_back("shutdown");}
                return {{},{{"decline","SendMessage",{{"to","team-lead"},{"message",ii::json::Object{{"type","shutdown_response"},{"request_id",body.object()["request_id"]},{"approve",false},{"reason","Finish pending messages"}}}}}}};
            }
            {std::lock_guard lock(mutex);seen.push_back(body.text());}return {"done",{}};
        };
        Fixture f(model);const auto leader=f.owner();f.teams->create(leader,{{"team_name","priorities"}});
        const auto peer=f.teams->spawn(leader,{{"name","peer"},{"prompt","peer ready"}}).data["session_id"].text();
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        f.teams->spawn(leader,{{"name","worker"},{"prompt","hold"}});CTEST_WAIT_VERIFY(entered.load(),5000);
        const a::ToolContext sender{peer,{},f.work};
        f.teams->send(sender,{{"to","worker"},{"summary","First peer message"},{"message","peer-1"}});
        f.teams->send(leader,{{"to","worker"},{"summary","Leader instruction"},{"message","leader"}});
        f.teams->send(sender,{{"to","worker"},{"summary","Second peer message"},{"message","peer-2"}});
        f.teams->send(leader,{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"}}}});
        released=true;CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        std::lock_guard lock(mutex);
        if(seen!=(std::vector<std::string>{"shutdown","leader","peer-1","peer-2"})){
            std::clog<<ii::json::serialize(f.teams->status(leader.sessionId));
            for(const auto& metadata:a::SessionStore(f.state+"/teams/sessions").list()){
                ii::json::Array messages;for(const auto& m:a::SessionStore(f.state+"/teams/sessions").load(metadata).messages)messages.push_back(a::toJson(m));
                std::clog<<ii::json::serialize(messages);
            }
        }
        CTEST_COMPARE(seen,(std::vector<std::string>{"shutdown","leader","peer-1","peer-2"}));
    }
    void teamAttachmentPreservesDisabledTaskToolsForEveryMember(){
        auto model=std::make_shared<FunctionModel>();bool exposed=false;
        model->reply=[&](const a::ModelRequest& r,const auto&)->a::ModelReply{for(const auto& tool:r.tools)exposed|=tool.name.starts_with("Task");return {"done",{}};};
        Fixture f(model,{},[](auto& options){options.taskToolsEnabled=false;});const auto leader=f.owner();CTEST_CHECK(!f.engine->taskToolsEnabled());
        f.teams->create(leader,{{"team_name","no-tasks"}});f.teams->spawn(leader,{{"name","worker"},{"prompt","Inspect available tools"}});
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());CTEST_CHECK(!exposed);
        CTEST_THROWS(Error,f.engine->runTaskTool(leader.sessionId,"TaskList"));
    }
    void failedMemberPublicationLeavesNoUnownedConversation(){
        Fixture f;const auto leader=f.owner();const auto created=f.teams->create(leader,{{"team_name","publication"}});
        const auto path=created.data["team_file_path"].text(),backup=path+".saved";
        CTEST_CHECK(agent_ctest::rename(path,backup));CTEST_CHECK(createNativeTestLink(backup,path));
        CTEST_THROWS(Error,f.teams->spawn(leader,{{"name","unpublished"},{"prompt","Must not execute"}}));
        CTEST_CHECK(a::SessionStore(f.state+"/teams/sessions").list().empty());
        CTEST_COMPARE(f.teams->status(leader.sessionId)["team"].object()["members"].array().size(),1);
        CTEST_CHECK(agent_ctest::remove(path));CTEST_CHECK(agent_ctest::rename(backup,path));CTEST_CHECK(!f.teams->remove(leader).isError);
    }
    void shutdownResponseCannotBeReplayedOrBorrowAnotherMembersRequest(){
        Fixture f;const auto leader=f.owner();f.teams->create(leader,{{"team_name","protocol"}});
        const auto first=f.teams->spawn(leader,{{"name","first"},{"prompt","Be ready"}}).data["session_id"].text();
        const auto second=f.teams->spawn(leader,{{"name","second"},{"prompt","Be ready"}}).data["session_id"].text();CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        const auto sent=f.teams->send(leader,{{"to","first"},{"message",ii::json::Object{{"type","shutdown_request"}}}});
        const auto request=sent.data["messages"].array().front().object()["message"].object()["request_id"].text();CTEST_CHECK(!request.empty());
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        ii::json::Object reply{{"to","team-lead"},{"message",ii::json::Object{{"type","shutdown_response"},{"request_id",request},{"approve",false}}}};
        CTEST_THROWS(Error,f.teams->send({second,{},f.work},reply));
        CTEST_THROWS(Error,f.teams->send({first,{},f.work},reply)); // Refusal needs a reason.
        auto protocol=reply["message"].object();protocol["reason"]="Still working";reply["message"]=protocol;
        CTEST_CHECK(!f.teams->send({first,{},f.work},reply).isError);
        CTEST_THROWS(Error,f.teams->send({first,{},f.work},reply));
        CTEST_CHECK(!f.teams->send(leader,{{"to","first"},{"summary","Continue after refusal"},{"message","Reply again"}}).isError);
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
    }
    void boundedMailboxPreservesInputsTheLeaderHasNotConsumed(){
        Fixture f(std::make_shared<ReplyModel>(),[](auto& options){options.maxMailboxMessages=2;});const auto leader=f.owner();f.teams->create(leader,{{"team_name","bounded"}});
        f.teams->spawn(leader,{{"name","worker"},{"prompt","Reply"}});CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        const auto before=f.engine->queuedInputs(leader.sessionId)["inputs"].array();CTEST_COMPARE(before.size(),2);
        f.teams->send(leader,{{"to","worker"},{"summary","Another run"},{"message","Reply again"}});CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        CTEST_COMPARE(f.engine->queuedInputs(leader.sessionId)["inputs"].array(),before);CTEST_COMPARE(f.teams->inbox(leader.sessionId)["total"].int32(),2);
        CTEST_CHECK(!f.teams->remove(leader).isError);CTEST_COMPARE(f.engine->queuedInputs(leader.sessionId)["count"].int32(),0);
    }
    void activeMembersPreventDeletionAndStopCooperatesWithCancellation(){
        auto model=std::make_shared<FunctionModel>();std::atomic_bool entered=false,cancelled=false;
        model->reply=[&](const auto&,const CancellationToken& token)->a::ModelReply{entered=true;while(!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));cancelled=true;token.throwIfCancelled();return {};};
        Fixture f(model);const auto leader=f.owner();f.teams->create(leader,{{"team_name","busy"}});
        CTEST_CHECK(!f.engine->runTeamTool(leader.sessionId,"Agent",{{"name","worker"},{"prompt","wait"}}).isError);CTEST_WAIT_VERIFY(entered.load(),5000);
        CTEST_THROWS(Error,f.teams->remove(leader));CTEST_CHECK(!f.teams->wait(leader.sessionId,0)["idle"].flag());
        CancellationToken stop;stop.cancel();CTEST_THROWS(Error,f.teams->wait(leader.sessionId,1000,stop));
        const auto ended=f.engine->endSession(leader.sessionId);
        // The parent has not run a model turn: no SessionStart activation ends,
        // but owned teammates must still be cancelled and joined.
        CTEST_CHECK(!ended["ended"].flag());CTEST_CHECK_MESSAGE(ended["diagnostics"].array().empty(),ii::json::serialize(ended).data());CTEST_CHECK(cancelled.load());
        CTEST_CHECK(f.teams->wait(leader.sessionId,100)["idle"].flag());CTEST_CHECK(!f.teams->remove(leader).isError);
    }
    void nativeMemberTasksShareTheLeaderBoard(){
        auto model=std::make_shared<FunctionModel>();std::atomic_int calls=0;
        model->reply=[&](const auto&,const auto&)->a::ModelReply{
            switch(calls++){
            case 0:return {{},{{"create","TaskCreate",{{"subject","MEMBER_TASK"},{"description","Visible to the leader"}}}}};
            case 1:return {{},{{"notify","SendMessage",{{"to","team-lead"},{"summary","Shared task created"},{"message","TASK_READY"}}}}};
            default:return {"done",{}};}
        };
        Fixture f(model);const auto leader=f.owner();f.teams->create(leader,{{"team_name","board"}});
        f.teams->spawn(leader,{{"name","builder"},{"prompt","Create a task"}});CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        const auto tasks=f.engine->runTaskTool(leader.sessionId,"TaskList").data["tasks"].array();CTEST_COMPARE(tasks.size(),1);CTEST_COMPARE(tasks.front().object()["subject"],"MEMBER_TASK");
    }
    void readOnlyMemberCanSendTextButCannotWriteOrEscalate(){
        auto model=std::make_shared<FunctionModel>();std::atomic_int calls=0;bool denied=false;
        model->reply=[&](const a::ModelRequest& r,const auto&)->a::ModelReply{
            switch(calls++){
            case 0:return {{},{{"write","Write",{{"file_path","forbidden.txt"},{"content","bad"}}}}};
            case 1:denied=r.messages.back().isError;return {{},{{"tell","SendMessage",{{"to","team-lead"},{"summary","Read-only scope enforced"},{"message","SCOPED_REPLY"}}}}};
            default:return {"done",{}};}
        };
        Fixture f(model,[](auto& options){a::SubagentDefinition p;p.name="reader";p.readOnly=true;options.definitions={p};});const auto leader=f.owner();
        f.teams->create(leader,{{"team_name","permissions"}});f.teams->spawn(leader,{{"name","reader"},{"subagent_type","reader"},{"prompt","Check scope"}});
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());CTEST_CHECK(denied);CTEST_CHECK(!agent_ctest::exists(f.work+"/forbidden.txt"));
        bool reply=false;for(const auto& v:f.teams->inbox(leader.sessionId)["messages"].array())reply|=v.object()["message"]=="SCOPED_REPLY";CTEST_CHECK(reply);
    }
    void modelShutdownDecisionPersistsBeforeTheMemberStops(){
        auto model=std::make_shared<FunctionModel>();std::atomic_int decisions=0,afterDecision=0;
        model->reply=[&](const a::ModelRequest& r,const auto&)->a::ModelReply{
            if(decisions.load()){++afterDecision;return {"must not run after shutdown",{}};}
            const auto text=r.messages.back().text;const auto envelope=ii::json::read_document(text.substr(text.find('{'))).value_or(ii::json::Item{}).object();
            const auto protocol=envelope["message"].object();if(protocol["type"]=="shutdown_request"){
                ++decisions;return {{},{{"shutdown","SendMessage",{{"to","team-lead"},{"message",ii::json::Object{{"type","shutdown_response"},{"request_id",protocol["request_id"]},{"approve",true}}}}}}};
            }return {"idle",{}};
        };
        Fixture f(model);const auto leader=f.owner();f.teams->create(leader,{{"team_name","shutdown"}});
        const auto member=f.teams->spawn(leader,{{"name","worker"},{"prompt","Be ready"}}).data["session_id"].text();CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        f.teams->send(leader,{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"},{"reason","Work completed"}}}});
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());CTEST_COMPARE(decisions.load(),1);CTEST_COMPARE(afterDecision.load(),0);
        const auto history=a::SessionStore(f.state+"/teams/sessions").load(member);bool paired=false;
        for(const auto& m:history.messages)if(m.role==a::MessageRole::Tool&&m.toolCallId=="shutdown"){paired=true;CTEST_CHECK(!m.isError);CTEST_CHECK(m.data["success"].flag());}CTEST_CHECK(paired);
        CTEST_THROWS(Error,f.teams->send(leader,{{"to","worker"},{"summary","late"},{"message","must remain stopped"}}));
    }
    void clearTransfersTheTeamBoardAndPendingLeaderNotifications(){
        Fixture f;auto leader=f.owner();f.teams->create(leader,{{"team_name","transfer"}});
        const auto board=f.teams->taskList(leader.sessionId);f.teams->spawn(leader,{{"name","worker"},{"prompt","reply"}});CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        const auto before=f.engine->queuedInputs(leader.sessionId)["count"].int32();CTEST_CHECK(before>0);
        const auto cleared=f.engine->clearSession(leader.sessionId);CTEST_CHECK_MESSAGE(cleared["complete"].flag(),ii::json::serialize(cleared).data());
        const auto next=cleared["session_id"].text();CTEST_CHECK_MESSAGE(!next.empty(),ii::json::serialize(cleared).data());
        CTEST_COMPARE(f.teams->taskList(next),board);CTEST_CHECK(f.teams->status(leader.sessionId)["team"].null());
        CTEST_COMPARE(f.engine->queuedInputs(leader.sessionId)["count"].int32(),0);CTEST_COMPARE(f.engine->queuedInputs(next)["count"].int32(),before);
        leader.sessionId=next;CTEST_CHECK(!f.teams->send(leader,{{"to","worker"},{"summary","Continue after clear"},{"message","Reply to the new leader"}}).isError);
        CTEST_CHECK(f.teams->wait(next,10000)["idle"].flag());CTEST_CHECK(f.engine->queuedInputs(next)["count"].int32()>before);
        CTEST_CHECK(!f.teams->remove(leader).isError);CTEST_COMPARE(f.engine->queuedInputs(next)["count"].int32(),0);
    }
    void restartRetainsIdentityButDoesNotRepeatMemberWork(){
        try {
        auto model=std::make_shared<FunctionModel>();std::atomic_int calls=0;model->reply=[&](const auto&,const auto&)->a::ModelReply{++calls;return {"finished",{}};};
        Fixture f(model);const auto leader=f.owner();f.teams->create(leader,{{"team_name","persistent"}});f.teams->spawn(leader,{{"name","worker"},{"prompt","Once"}});
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());const auto count=calls.load();const auto board=f.teams->taskList(leader.sessionId);
        f.engine.reset();f.teams->close();f.options.additionalTools.clear();f.options.additionalToolsProvider={};f.options.taskListId={};f.options.hooks.clear();f.teams.reset();
        a::TeamsOptions options;options.workingDirectory=f.work;a::Teams reopened(model,f.registry,f.policy,f.options,options);
        CTEST_COMPARE(reopened.taskList(leader.sessionId),board);CTEST_COMPARE(calls.load(),count);CTEST_COMPARE(reopened.status(leader.sessionId)["team"].object()["members"].array().size(),2);
        CTEST_THROWS(Error,reopened.send(leader,{{"to","worker"},{"summary","explicit restart is not yet supported"},{"message","do not silently replay"}}));
        CTEST_CHECK(!reopened.remove(leader).isError);
        } catch (const std::exception &error) { agent_ctest::fail(__FILE__, __LINE__, error.what()); }
    }
    void teamIdentityIsolationAndFreshTaskNamespaces(){
        Fixture f;const auto leader=f.owner(),other=f.owner();
        const auto made=f.teams->create(leader,{{"team_name","studio"},{"description","Coordinate work"}});
        CTEST_CHECK(!made.isError);CTEST_COMPARE(made.data["team_name"].text(),"studio");
        CTEST_CHECK(!f.teams->status(leader.sessionId)["team"].null());CTEST_CHECK(f.teams->status(other.sessionId)["team"].null());
        CTEST_THROWS(Error,f.teams->create(leader,{{"team_name","another"}}));
        const auto second=f.teams->create(other,{{"team_name","studio"}});CTEST_CHECK(second.data["team_name"]!=made.data["team_name"]);
        const auto task=f.engine->runTaskTool(leader.sessionId,"TaskCreate",{{"subject","Shared work"},{"description","Team task"}});
        CTEST_CHECK_MESSAGE(!task.isError,(task.text).c_str());CTEST_COMPARE(f.engine->runTaskTool(leader.sessionId,"TaskList").data["tasks"].array().size(),1);
        CTEST_CHECK(f.engine->runTaskTool(other.sessionId,"TaskList").data["tasks"].array().empty());
        CTEST_CHECK(!f.teams->remove(leader).isError);CTEST_CHECK(f.teams->status(leader.sessionId)["team"].null());
        CTEST_CHECK(f.engine->runTaskTool(leader.sessionId,"TaskList").data["tasks"].array().empty());
    }
    void memberActuallyRunsAndRepliesToTheLeader(){
        Fixture f;const auto leader=f.owner();f.teams->create(leader,{{"team_name","workers"}});
        const auto started=f.teams->spawn(leader,{{"name","reader"},{"prompt","Report your result"}});
        CTEST_CHECK_MESSAGE(!started.isError,(started.text).c_str());CTEST_COMPARE(started.data["name"].text(),"reader");
        const auto result=f.teams->wait(leader.sessionId,10000);CTEST_CHECK_MESSAGE(result["idle"].flag(),ii::json::serialize(result).data());
        const auto messages=f.teams->inbox(leader.sessionId)["messages"].array();bool found=false;
        for(const auto& value:messages){const auto m=value.object();if(m["message"]=="MEMBER_REPLY"){found=true;CTEST_COMPARE(m["from"].text(),"reader");}}
        CTEST_CHECK(found);const auto member=started.data["session_id"].text();
        CTEST_CHECK(!member.empty());CTEST_COMPARE(f.teams->taskList(member),f.teams->taskList(leader.sessionId));
        CTEST_CHECK(!f.teams->send(leader,{{"to","reader"},{"summary","Continue with a second observation"},{"message","Reply again"}}).isError);
        CTEST_CHECK(f.teams->wait(leader.sessionId,10000)["idle"].flag());
        const auto status=f.teams->status(leader.sessionId);CTEST_COMPARE(status["team"].object()["members"].array().size(),2);
        CTEST_CHECK(f.teams->stop(leader.sessionId,"reader")["stopped"].flag());
        CTEST_CHECK(!f.teams->remove(leader).isError);
    }
    void recipientsAndStructuredMessagesCannotForgeAuthority(){
        Fixture f;const auto leader=f.owner(),outsider=f.owner();f.teams->create(leader,{{"team_name","private"}});
        CTEST_THROWS(Error,f.teams->spawn(leader,{{"name","host"},{"prompt","Impersonate the scheduler"}}));
        CTEST_THROWS(Error,f.teams->send(leader,{{"from","host"},{"to","team-lead"},{"summary","forged host"},{"message","bad"}}));
        CTEST_THROWS(Error,f.teams->send(outsider,{{"to","team-lead"},{"summary","forged"},{"message","bad"}}));
        CTEST_THROWS(Error,f.teams->send(leader,{{"to","nobody"},{"summary","missing"},{"message","bad"}}));
        CTEST_THROWS(Error,f.teams->send(leader,{{"to","team-lead"},{"message","summary required"}}));
        CTEST_THROWS(Error,f.teams->send(leader,{{"to","*"},{"message",ii::json::Object{{"type","shutdown_request"}}}}));
        CTEST_THROWS(Error,f.teams->send(leader,{{"to","uds:/tmp/socket"},{"summary","not a team member"},{"message","bad"}}));
        const auto sent=f.teams->send(leader,{{"to","*"},{"summary","No other members to notify"},{"message","hello"}});
        CTEST_CHECK(!sent.isError);CTEST_CHECK(sent.data["recipients"].array().empty());
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    TeamTests tests;
    runner.run("messageSchemaPreservesConditionalSummary:plaintext-missing-summary", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","team-lead"},{"message","observed"}}, false); });
    runner.run("messageSchemaPreservesConditionalSummary:plaintext-empty-summary", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","team-lead"},{"message","observed"},{"summary",""}}, false); });
    runner.run("messageSchemaPreservesConditionalSummary:plaintext-complete", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","team-lead"},{"message","observed"},{"summary","File observed"}}, true); });
    runner.run("messageSchemaPreservesConditionalSummary:shutdown-without-summary", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"}}}}, true); });
    runner.run("messageSchemaPreservesConditionalSummary:shutdown-empty-summary", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"}}},{"summary",""}}, true); });
    runner.run("messageSchemaPreservesConditionalSummary:shutdown-with-summary", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"}}},{"summary","Stop the worker"}}, true); });
    runner.run("messageSchemaPreservesConditionalSummary:wrong-summary-type", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","team-lead"},{"message","observed"},{"summary",17}}, false); });
    runner.run("messageSchemaPreservesConditionalSummary:unknown-control-type", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","worker"},{"message",ii::json::Object{{"type","unknown"}}}}, false); });
    runner.run("messageSchemaPreservesConditionalSummary:leader-cannot-respond", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","team-lead"},{"message",ii::json::Object{{"type","shutdown_response"},{"request_id","invented"},{"approve",true}}}}, false); });
    runner.run("messageSchemaPreservesConditionalSummary:request-id-is-host-owned", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"},{"request_id","invented"}}}}, false); });
    runner.run("messageSchemaPreservesConditionalSummary:request-cannot-approve", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"},{"approve",true}}}}, false); });
    runner.run("messageSchemaPreservesConditionalSummary:request-empty-reason", [&] { tests.messageSchemaPreservesConditionalSummary(ii::json::Object{{"to","worker"},{"message",ii::json::Object{{"type","shutdown_request"},{"reason",""}}}}, true); });
    runner.run("teammateSchemaTracksOnlyItsPendingShutdown", [&] { tests.teammateSchemaTracksOnlyItsPendingShutdown(); });
    runner.run("directTeamCallsUseTheAdvertisedProvider", [&] { tests.directTeamCallsUseTheAdvertisedProvider(); });
    runner.run("rejectedShutdownResponseDoesNotInventPendingRequest", [&] { tests.rejectedShutdownResponseDoesNotInventPendingRequest(); });
    runner.run("automaticClaimsRespectHostOptOut:automatic-off", [&] { tests.automaticClaimsRespectHostOptOut(false, true); });
    runner.run("automaticClaimsRespectHostOptOut:tasks-off", [&] { tests.automaticClaimsRespectHostOptOut(true, false); });
    runner.run("undeliverableClaimRetainsIntentAndDoesNotRunOrClaimAgain", [&] { tests.undeliverableClaimRetainsIntentAndDoesNotRunOrClaimAgain(); });
    runner.run("oversizedAssignmentIsRejectedBeforeClaimAndCanBeCorrected", [&] { tests.oversizedAssignmentIsRejectedBeforeClaimAndCanBeCorrected(); });
    runner.run("peerSummaryIsLimitedToTheCurrentRun", [&] { tests.peerSummaryIsLimitedToTheCurrentRun(); });
    runner.run("automaticTasksAreClaimedAtStartupAndAfterIdle", [&] { tests.automaticTasksAreClaimedAtStartupAndAfterIdle(); });
    runner.run("idleMembersClaimEachEligibleTaskOnceAndRespectDependencies", [&] { tests.idleMembersClaimEachEligibleTaskOnceAndRespectDependencies(); });
    runner.run("idleNotificationsDoNotCopyTheFinalAnswer", [&] { tests.idleNotificationsDoNotCopyTheFinalAnswer(); });
    runner.run("queuedTeamMessagesUseShutdownLeaderAndPeerPriority", [&] { tests.queuedTeamMessagesUseShutdownLeaderAndPeerPriority(); });
    runner.run("teamAttachmentPreservesDisabledTaskToolsForEveryMember", [&] { tests.teamAttachmentPreservesDisabledTaskToolsForEveryMember(); });
    runner.run("failedMemberPublicationLeavesNoUnownedConversation", [&] { tests.failedMemberPublicationLeavesNoUnownedConversation(); });
    runner.run("shutdownResponseCannotBeReplayedOrBorrowAnotherMembersRequest", [&] { tests.shutdownResponseCannotBeReplayedOrBorrowAnotherMembersRequest(); });
    runner.run("boundedMailboxPreservesInputsTheLeaderHasNotConsumed", [&] { tests.boundedMailboxPreservesInputsTheLeaderHasNotConsumed(); });
    runner.run("activeMembersPreventDeletionAndStopCooperatesWithCancellation", [&] { tests.activeMembersPreventDeletionAndStopCooperatesWithCancellation(); });
    runner.run("nativeMemberTasksShareTheLeaderBoard", [&] { tests.nativeMemberTasksShareTheLeaderBoard(); });
    runner.run("readOnlyMemberCanSendTextButCannotWriteOrEscalate", [&] { tests.readOnlyMemberCanSendTextButCannotWriteOrEscalate(); });
    runner.run("modelShutdownDecisionPersistsBeforeTheMemberStops", [&] { tests.modelShutdownDecisionPersistsBeforeTheMemberStops(); });
    runner.run("clearTransfersTheTeamBoardAndPendingLeaderNotifications", [&] { tests.clearTransfersTheTeamBoardAndPendingLeaderNotifications(); });
    runner.run("restartRetainsIdentityButDoesNotRepeatMemberWork", [&] { tests.restartRetainsIdentityButDoesNotRepeatMemberWork(); });
    runner.run("teamIdentityIsolationAndFreshTaskNamespaces", [&] { tests.teamIdentityIsolationAndFreshTaskNamespaces(); });
    runner.run("memberActuallyRunsAndRepliesToTheLeader", [&] { tests.memberActuallyRunsAndRepliesToTheLeader(); });
    runner.run("recipientsAndStructuredMessagesCannotForgeAuthority", [&] { tests.recipientsAndStructuredMessagesCannotForgeAuthority(); });
    return runner.result();
}
