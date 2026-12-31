#include "NativeFixture.h"
#include <AgentText.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <map>
#include <chrono>
#include <AgentFiles.h>
#include "iiMultimodalAgent/agent/PermissionRequests.h"
#include "iiMultimodalAgent/agent/PermissionSettings.h"
#include "iiMultimodalAgent/agent/Api.h"
#include "iiMultimodalAgent/agent/McpServer.h"
#include "EventWait.h"
#include <future>
#include <atomic>
#include <barrier>
#include <mutex>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
using namespace std::chrono_literals;
class WriteModel final:public a::Model {
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken& token,const TextCallback&) override {
        token.throwIfCancelled();
        for(const auto& message:request.messages)if(message.role==a::MessageRole::Tool)return {"DONE"};
        return {{},{{"write","Write",{{"path","original.txt"},{"content","ORIGINAL"}}}}};
    }
};
ii::json::Object apiCall(a::Api& api,const std::string& method,const ii::json::Object& params={},const std::string& auth=std::string(48,'a')) {
    auto handle=api.dispatch(method,params,auth);if(handle.result.wait_for(3s)!=std::future_status::ready)throw std::runtime_error("API timeout");
    return handle.result.get().object();
}
struct Wire {
    iiMultimodalAgent::mcp::ServerSession session;int sequence=0;std::map<int,ii::json::Object> replies;ii::json::Array notifications;
    explicit Wire(iiMultimodalAgent::mcp::ServerOptions options):session(options) {
        call("initialize",{{"protocolVersion","2025-11-25"},{"capabilities",ii::json::Object{}},{"clientInfo",ii::json::Object{{"name","permission-test"},{"version","1"}}}});
        session.receive({{"jsonrpc","2.0"},{"method","notifications/initialized"}});
    }
    int send(const std::string& method,const ii::json::Object& params={}) {
        const auto id=++sequence;session.receive({{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",params}});return id;
    }
    ii::json::Object get(int id) {
        auto timer=std::chrono::steady_clock::now();timer=std::chrono::steady_clock::now();while(!replies.contains(id)&&std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-timer).count()<3000) {
            for(const auto& value:session.takeMessages(10)){const auto message=value.object();
                if(message.contains("id"))replies.insert_or_assign(message["id"].int32(),message);else notifications.push_back(message);}
        }
        if(!replies.contains(id))throw std::runtime_error("MCP response timeout");return agent_text::extract(replies,id);
    }
    ii::json::Object call(const std::string& method,const ii::json::Object& params={}) {return get(send(method,params));}
};
}
class PermissionRequestsTests final {
public:
    void mcpModelAndChildRequestsReachTheConnectionChannel() {
        agent_ctest::Workspace root;const auto work=root.join("work");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work));
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Default,std::vector<a::PermissionRule>{
            {"iiLocalLLM.agent.run",a::PermissionBehavior::Allow},{"iiLocalLLM.agent.agents.run",a::PermissionBehavior::Allow},{"Agent",a::PermissionBehavior::Allow}});
        auto model=std::make_shared<WriteModel>();a::EngineOptions engineOptions{.decision={.enabled=false}};engineOptions.sessionsDirectory=root.join("sessions");engineOptions.compaction.automatic=false;
        a::SubagentOptions childOptions;childOptions.workingDirectory=work;childOptions.stateDirectory=root.join("children");
        auto children=std::make_shared<a::Subagents>(model,registry,policy,engineOptions,childOptions);a::Subagents::attach(engineOptions,children);
        auto engine=std::make_shared<a::Engine>(model,registry,policy,engineOptions);a::McpServerOptions config;
        config.workingDirectory=work;config.engine=engine;config.model="fixture";config.permissionRequests=a::PermissionRequestsOptions{};
        Wire wire(a::mcpServerOptions(registry,policy,config));std::string parent;
        for(bool child:{false,true}) {
            const auto operation=wire.send("tools/call",{{"name",child?"iiLocalLLM.agent.agents.run":"iiLocalLLM.agent.run"},
                {"arguments",ii::json::Object{{"prompt","write"}}},{"_meta",ii::json::Object{{"progressToken",child?"child":"parent"}}}});
            ii::json::Array requests;CTEST_WAIT_VERIFY(!(requests=wire.call("iisacc/permissions/pending")["result"].object()["requests"].array()).empty(),3000);
            const auto prompt=requests.front().object();if(child)CTEST_CHECK(prompt["session_id"]!=parent);else parent=prompt["session_id"].text();
            CTEST_COMPARE(prompt["request"].object()["tool_name"],"Write");
            CTEST_CHECK(wire.call("iisacc/permissions/respond",{{"request_id",prompt["request_id"]},{"decision",ii::json::Object{{"behavior","allow"},
                {"updatedInput",ii::json::Object{{"path",child?"child.txt":"parent.txt"},{"content","CHANNEL"}}}}}})["result"].object()["accepted"].flag());
            const auto result=wire.get(operation);CTEST_CHECK_MESSAGE(!result.contains("error"),(std::string(ii::json::serialize(result))).c_str());
            CTEST_CHECK(!result["result"].object()["isError"].flag());CTEST_CHECK(agent_ctest::exists(iiFileProvider::fsio::PathInfo(work).join(child?"child.txt":"parent.txt")));
        }
    }
    void boundedPendingAndHistoryRetainOnlyValidPagesAndRecentResponses() {
        agent_ctest::Workspace work;a::PermissionRequestsOptions limits;limits.maxPending=2;limits.maxHistory=1;
        a::PermissionRequests broker(limits);auto make=[&](std::string id){return broker.begin({id,"Write",{}},{a::PermissionBehavior::Ask},{"session","run",work.path()});};
        const auto one=make("one"),two=make("two");CTEST_THROWS(Error,make("three"));
        const auto page=broker.pending(0,1);CTEST_COMPARE(page["requests"].array().size(),1);CTEST_COMPARE(page["pending_count"],2);
        CTEST_COMPARE(broker.pending(page["next_cursor"].integer())["requests"].array().front().object()["request_id"],two.request["request_id"]);
        CTEST_CHECK(broker.respond(one.request["request_id"].text(),{{"behavior","deny"}})["accepted"].flag());
        const auto three=make("three");CTEST_CHECK(broker.respond(two.request["request_id"].text(),{{"behavior","deny"}})["accepted"].flag());
        CTEST_THROWS(Error,broker.respond(one.request["request_id"].text(),{{"behavior","deny"}}));
        CTEST_COMPARE(broker.wait(one).behavior,a::PermissionBehavior::Deny); // A live ticket survives history eviction.
        broker.close();ii::json::Object status;(void)broker.wait(three,{},&status);CTEST_COMPARE(status["status"],"closed");
    }
    void apiControlsBypassFullQueueAndChildrenUseTheAuthenticatedChannel() {
        agent_ctest::Workspace root;a::ApiOptions config{.engine={.decision={.enabled=false}}};config.workingDirectory=root.join("work");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(config.workingDirectory));
        config.stateDirectory=root.join("state");config.clientTokens={{"society",std::string(48,'a')},{"dreamscapes",std::string(48,'b')}};
        config.permissionRequests=a::PermissionRequestsOptions{};config.maxConcurrentRequests=1;config.maxQueuedRequests=0;
        config.subagentsEnabled=true;config.engine.compaction.automatic=false;
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,config.workingDirectory);
        a::PermissionSettingsOptions settings;settings.workingDirectory=config.workingDirectory;
        auto policy=std::make_shared<a::SettingsPermissionPolicy>(settings,std::vector<a::PermissionRule>{{"Agent",a::PermissionBehavior::Allow}});
        a::Api api(std::make_shared<WriteModel>(),registry,policy,config);
        CTEST_CHECK(apiCall(api,"agent.info")["permission_requests_enabled"].flag());
        const auto id=apiCall(api,"agent.sessions.create",{{"model","fixture"}}).field("session_id");
        for(bool child:{false,true}) {
            auto running=api.dispatch(child?"agent.agents.run":"agent.run",{{"session_id",id},{"prompt","write"}},std::string(48,'a'));
            ii::json::Array requests;CTEST_WAIT_VERIFY(!(requests=apiCall(api,"agent.permissions.pending")["requests"].array()).empty(),3000);
            CTEST_COMPARE(requests.size(),1);const auto prompt=requests.front().object();
            CTEST_COMPARE(prompt["request"].object()["tool_name"],"Write");
            if(child)CTEST_CHECK(prompt["session_id"]!=id);else CTEST_COMPARE(prompt["session_id"],id);
            CTEST_CHECK(apiCall(api,"agent.permissions.pending",{},std::string(48,'b'))["requests"].array().empty());
            const ii::json::Object decision{{"behavior","allow"},{"updatedInput",ii::json::Object{{"path",child?"child.txt":"approved.txt"},{"content","CLIENT"}}}};
            const ii::json::Object response{{"request_id",prompt["request_id"]},{"decision",decision}};
            CTEST_THROWS(Error,apiCall(api,"agent.permissions.respond",response,std::string(48,'b')));
            CTEST_THROWS(Error,apiCall(api,"agent.permissions.respond",response,"invalid"));
            CTEST_THROWS(Error,apiCall(api,"agent.info")); // Ordinary worker capacity is exhausted.
            CTEST_CHECK(apiCall(api,"agent.permissions.respond",response)["accepted"].flag());
            CTEST_CHECK(running.result.wait_for(3s)==std::future_status::ready);const auto result=running.result.get().object();
            if(child)CTEST_CHECK_MESSAGE(!result["is_error"].flag(),(std::string(ii::json::serialize(result))).c_str());
            else CTEST_COMPARE(result["status"],"completed");
            iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(config.workingDirectory).join(child?"child.txt":"approved.txt"));CTEST_CHECK(agent_files::openRead(file,filePathForIO));CTEST_COMPARE(agent_files::read(file,file.size()),std::string("CLIENT"));
            CTEST_CHECK(apiCall(api,"agent.permissions.pending")["requests"].array().empty());
        }
        CTEST_CHECK(!agent_ctest::exists(iiFileProvider::fsio::PathInfo(config.workingDirectory).join("original.txt")));
    }
    void mcpControlPoolCannotBeStarvedByWaitingToolsAndRepliesStayConnectionBound() {
        agent_ctest::Workspace work;auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work.path());
        a::McpServerOptions config;config.workingDirectory=work.path();config.permissionRequests=a::PermissionRequestsOptions{};
        auto options=a::mcpServerOptions(registry,std::make_shared<a::RulePolicy>(),config);
        options.maxConcurrentRequests=1;options.maxQueuedRequests=0;Wire first(options),other(options);
        const auto tools=first.call("tools/list")["result"].object()["tools"].array();
        for(const auto& tool:tools)CTEST_CHECK(!tool.object()["name"].text().contains("permissions.respond"));
        const auto writing=first.send("tools/call",{{"name","Write"},{"arguments",ii::json::Object{{"path","original.txt"},{"content","ORIGINAL"}}},
            {"_meta",ii::json::Object{{"progressToken","write-progress"}}}});
        ii::json::Array requests;CTEST_WAIT_VERIFY(!(requests=first.call("iisacc/permissions/pending")["result"].object()["requests"].array()).empty(),3000);
        const auto prompt=requests.front().object();CTEST_CHECK(other.call("iisacc/permissions/pending")["result"].object()["requests"].array().empty());
        const ii::json::Object response{{"request_id",prompt["request_id"]},{"decision",ii::json::Object{{"behavior","allow"},{"updatedInput",ii::json::Object{{"path","approved.txt"},{"content","MCP"}}}}}};
        CTEST_CHECK(other.call("iisacc/permissions/respond",response).contains("error"));
        CTEST_CHECK(first.call("tools/list").contains("error"));
        CTEST_CHECK(first.call("iisacc/permissions/respond",response)["result"].object()["accepted"].flag());
        CTEST_CHECK(!first.get(writing)["result"].object()["isError"].flag());
        CTEST_CHECK(first.call("iisacc/permissions/respond",response)["result"].object()["replayed"].flag());
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(work.join("approved.txt"));CTEST_CHECK(agent_files::openRead(file,filePathForIO));CTEST_COMPARE(agent_files::read(file,file.size()),std::string("MCP"));
        CTEST_CHECK(!agent_ctest::exists(work.join("original.txt")));bool asked=false,resolved=false;double last=-1;
        for(const auto& v:first.notifications){const auto p=v.object()["params"].object();if(!p.contains("progress"))continue;
            CTEST_CHECK(p["progress"].number()>last);last=p["progress"].number();const auto event=p["_meta"].object()["iisacc/agentEvent"].object();
            asked|=event["event"]=="permission_requested";resolved|=event["event"]=="permission_resolved";}
        CTEST_CHECK(asked);CTEST_CHECK(resolved);
    }
    void clientWinsAgainstACooperativeHookAndOnlyItsUpdatesAreApplied() {
        agent_ctest::Workspace work;auto broker=std::make_shared<a::PermissionRequests>();
        a::PermissionSettingsOptions settings;settings.workingDirectory=work.path();auto policy=std::make_shared<a::SettingsPermissionPolicy>(settings);
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work.path());
        std::promise<void> entered;std::atomic_bool stopped=false;
        a::ToolRunnerOptions options;options.permissionRequests=broker;
        options.hooks.push_back([&](const a::HookInput& input,const CancellationToken& token){a::HookResult result;
            if(input.kind!=a::HookKind::PermissionRequest)return result;
            entered.set_value();while(!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));stopped=true;
            result.permissionResponse=a::PermissionResponse{a::PermissionBehavior::Allow};
            result.permissionResponse->updatedArguments=ii::json::Object{{"path","loser.txt"},{"content","LOSER"}};return result;});
        CancellationToken cancellation;
        auto running=std::async(std::launch::async,[&]{return a::ToolRunner(registry,policy,options).run({"write","Write",{{"path","original.txt"},{"content","ORIGINAL"}}},{"session","run",work.path(),{},cancellation});});
        struct CancelOnExit {CancellationToken token;~CancelOnExit(){token.cancel();}} cleanup{cancellation};
        CTEST_CHECK(entered.get_future().wait_for(std::chrono::seconds(3))==std::future_status::ready);
        const auto pending=broker->pending()["requests"].array();CTEST_COMPARE(pending.size(),1);const auto id=pending.front().object()["request_id"].text();
        const ii::json::Array updates{ii::json::Object{{"type","addRules"},{"destination","session"},{"behavior","allow"},
            {"rules",ii::json::Array{ii::json::Object{{"toolName","Write"},{"ruleContent","/future.txt"}}}}}};
        CTEST_CHECK(broker->respond(id,{{"behavior","allow"},{"updatedInput",ii::json::Object{{"path","approved.txt"},{"content","CLIENT"}}},{"updatedPermissions",updates}})["accepted"].flag());
        const auto result=running.get();CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(stopped);
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(work.join("approved.txt"));CTEST_CHECK(agent_files::openRead(file,filePathForIO));CTEST_COMPARE(agent_files::read(file,file.size()),std::string("CLIENT"));
        CTEST_CHECK(!agent_ctest::exists(work.join("original.txt")));CTEST_CHECK(!agent_ctest::exists(work.join("loser.txt")));
        CTEST_COMPARE(policy->decide({"Write"},{{"path","future.txt"}},{"session",{},work.path()}).behavior,a::PermissionBehavior::Allow);
    }
    void hookWinnerDismissesTheRemotePromptAndHostDenyNeverPrompts() {
        agent_ctest::Workspace work;auto broker=std::make_shared<a::PermissionRequests>();auto registry=std::make_shared<a::ToolRegistry>();
        a::registerWorkspaceTools(*registry,work.path());a::ToolRunnerOptions options;options.permissionRequests=broker;
        options.hooks.push_back([](const a::HookInput& input,const auto&){a::HookResult r;if(input.kind==a::HookKind::PermissionRequest)r.permissionResponse=a::PermissionResponse{a::PermissionBehavior::Allow};return r;});
        std::string id;bool resolved=false;
        auto observe=[&](const a::Event& event){if(event.kind==a::EventKind::PermissionRequested)id=event.data["request_id"].text();if(event.kind==a::EventKind::PermissionResolved)resolved=true;};
        const auto result=a::ToolRunner(registry,std::make_shared<a::RulePolicy>(),options).run({"write","Write",{{"path","hook.txt"},{"content","HOOK"}}},{"session","run",work.path()},observe);
        CTEST_CHECK(!result.isError);CTEST_CHECK(!id.empty());CTEST_CHECK(resolved);
        CTEST_CHECK(!broker->respond(id,{{"behavior","deny"},{"message","LATE"}})["accepted"].flag());
        auto deny=std::make_shared<a::RulePolicy>(a::PermissionMode::Default,std::vector<a::PermissionRule>{{"Write",a::PermissionBehavior::Deny}});id.clear();
        CTEST_CHECK(a::ToolRunner(registry,deny,options).run({"denied","Write",{{"path","denied.txt"},{"content","NO"}}},{"session","run",work.path()},observe).isError);
        CTEST_CHECK(id.empty());CTEST_CHECK(!agent_ctest::exists(work.join("denied.txt")));
    }
    void repliesAreBoundToOneChannelAndCannotBeReplayedAsNewWork() {
        agent_ctest::Workspace work;a::PermissionRequests first,other;
        auto ticket=first.begin({"write-1","Write",{{"path","out.txt"},{"content","ORIGINAL"}}},
            {a::PermissionBehavior::Ask,"Host decision"},{"session","run",work.path()});
        const auto id=ticket.request["request_id"].text();CTEST_CHECK(!id.empty());
        const ii::json::Object response{{"behavior","allow"},{"updatedInput",ii::json::Object{{"path","approved.txt"},{"content","APPROVED"}}}};
        CTEST_THROWS(Error,other.respond(id,response));
        CTEST_COMPARE(first.pending()["requests"].array().size(),1);
        CTEST_CHECK(first.respond(id,response)["accepted"].flag());
        CTEST_CHECK(first.respond(id,response)["replayed"].flag());
        CTEST_THROWS(Error,first.respond(id,{{"behavior","deny"},{"message","LATE"}}));
        const auto result=first.wait(ticket);CTEST_COMPARE(result.behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(result.updatedArguments->field("content"),"APPROVED");CTEST_CHECK(first.pending()["requests"].array().empty());
    }
    void cancellationTimeoutAndCloseLeaveNoPendingApproval() {
        agent_ctest::Workspace work;a::PermissionRequestsOptions options;options.timeoutMs=25;a::PermissionRequests broker(options);
        auto make=[&]{return broker.begin({"write","Write",{}},{a::PermissionBehavior::Ask},{"session","run",work.path()});};
        const auto expired=make();ii::json::Object status;CTEST_COMPARE(broker.wait(expired,{},&status).behavior,a::PermissionBehavior::Deny);
        CTEST_COMPARE(status["status"],"expired");CTEST_CHECK(broker.pending()["requests"].array().empty());
        CTEST_CHECK(!broker.respond(expired.request["request_id"].text(),{{"behavior","allow"}})["accepted"].flag());
        const auto cancelled=make();CancellationToken token;token.cancel();CTEST_THROWS(Error,broker.wait(cancelled,token));
        const auto closed=make();broker.close();CTEST_COMPARE(broker.wait(closed).behavior,a::PermissionBehavior::Deny);
        CTEST_CHECK(broker.pending()["requests"].array().empty());CTEST_THROWS(Error,make());
    }
    void invalidAndOversizedResponsesCannotConsumeTheRequest() {
        agent_ctest::Workspace work;a::PermissionRequests broker;auto ticket=broker.begin({"call","Write",{}},{a::PermissionBehavior::Ask},{"session","run",work.path()});
        const auto id=ticket.request["request_id"].text();
        for(const auto& response:ii::json::Array{ii::json::Object{{"behavior","ask"}},ii::json::Object{{"behavior","allow"},{"interrupt",true}},
            ii::json::Object{{"behavior","allow"},{"updatedPermissions",ii::json::Array{ii::json::Object{{"type","unknown"}}}}},
            ii::json::Object{{"behavior","allow"},{"toolUseID","wrong"}}}) {
            CTEST_THROWS(Error,broker.respond(id,response.object()));CTEST_COMPARE(broker.pending()["requests"].array().size(),1);
        }
        CTEST_THROWS(Error,broker.respond(id,{{"behavior","allow"},{"updatedInput",ii::json::Object{{"content",std::string(2*1024*1024,'x')}}}}));
        CTEST_COMPARE(broker.pending()["requests"].array().size(),1);
        CTEST_CHECK(broker.respond(id,{{"behavior","allow"},{"updatedInput",ii::json::Object{}}})["accepted"].flag());
        CTEST_CHECK(!broker.wait(ticket).updatedArguments); // Mobile empty-input approval retains the original input.
    }
    void simultaneousConflictingResponsesHaveExactlyOneWinner() {
        agent_ctest::Workspace work;a::PermissionRequests broker;const auto ticket=broker.begin({"call","Write",{}},{a::PermissionBehavior::Ask},{"session","run",work.path()});
        std::barrier ready(8);std::atomic_int winner=-1,accepted=0,conflicts=0;std::vector<std::future<void>> jobs;
        for(int i=0;i<8;++i)jobs.push_back(std::async(std::launch::async,[&,i]{ready.arrive_and_wait();try{
            const auto reply=broker.respond(ticket.request["request_id"].text(),{{"behavior","deny"},{"message",std::to_string(i)}});
            if(reply["accepted"].flag()){++accepted;winner=i;}
        }catch(const Error& error){if(error.code()==ErrorCode::AlreadyExists)++conflicts;else throw;}}));
        for(auto& job:jobs)job.get();CTEST_COMPARE(accepted.load(),1);CTEST_COMPARE(conflicts.load(),7);CTEST_COMPARE(broker.wait(ticket).message,std::to_string(winner.load()));
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    PermissionRequestsTests tests;
    runner.run("mcpModelAndChildRequestsReachTheConnectionChannel", [&] { tests.mcpModelAndChildRequestsReachTheConnectionChannel(); });
    runner.run("boundedPendingAndHistoryRetainOnlyValidPagesAndRecentResponses", [&] { tests.boundedPendingAndHistoryRetainOnlyValidPagesAndRecentResponses(); });
    runner.run("apiControlsBypassFullQueueAndChildrenUseTheAuthenticatedChannel", [&] { tests.apiControlsBypassFullQueueAndChildrenUseTheAuthenticatedChannel(); });
    runner.run("mcpControlPoolCannotBeStarvedByWaitingToolsAndRepliesStayConnectionBound", [&] { tests.mcpControlPoolCannotBeStarvedByWaitingToolsAndRepliesStayConnectionBound(); });
    runner.run("clientWinsAgainstACooperativeHookAndOnlyItsUpdatesAreApplied", [&] { tests.clientWinsAgainstACooperativeHookAndOnlyItsUpdatesAreApplied(); });
    runner.run("hookWinnerDismissesTheRemotePromptAndHostDenyNeverPrompts", [&] { tests.hookWinnerDismissesTheRemotePromptAndHostDenyNeverPrompts(); });
    runner.run("repliesAreBoundToOneChannelAndCannotBeReplayedAsNewWork", [&] { tests.repliesAreBoundToOneChannelAndCannotBeReplayedAsNewWork(); });
    runner.run("cancellationTimeoutAndCloseLeaveNoPendingApproval", [&] { tests.cancellationTimeoutAndCloseLeaveNoPendingApproval(); });
    runner.run("invalidAndOversizedResponsesCannotConsumeTheRequest", [&] { tests.invalidAndOversizedResponsesCannotConsumeTheRequest(); });
    runner.run("simultaneousConflictingResponsesHaveExactlyOneWinner", [&] { tests.simultaneousConflictingResponsesHaveExactlyOneWinner(); });
    return runner.result();
}
