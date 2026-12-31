#include <format>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <memory>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/CommandHooks.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iiMultimodalAgent/agent/Subagents.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <thread>
#include <future>
#include <mutex>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
ii::json::Object settings(ii::json::Object hook,const std::string& event="PostToolUse") {
    return {{"hooks",ii::json::Object{{event,ii::json::Array{ii::json::Object{{"hooks",ii::json::Array{hook}}}}}}}};
}
a::CommandHookOptions options(const std::string& path) {a::CommandHookOptions result;result.workingDirectory=path;result.environment={};return result;}
a::HookInput input() {return {a::HookKind::AfterTool,"session","run",{"call","Read",{{"path","file.txt"}}},{"observed"},{}};}
void write(const std::string& path,const std::string& value="release") {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(file,filePathForIO)||agent_files::write(file,value)!=value.size())throw std::runtime_error("Cannot write hook fixture");
}
const std::string waitForRelease="cat > input.json; touch ready; while [ ! -f release ]; do sleep .01; done; touch completed; printf '%s\\n' '{\"systemMessage\":\"BACKGROUND_CONTEXT\"}'";
class Model final:public a::Model {
public:
    std::mutex mutex;std::vector<a::ModelRequest> requests;
    std::atomic_bool block=false,waiting=false;
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken& token,const TextCallback&) override {
        {std::lock_guard lock(mutex);requests.push_back(request);}
        if(block){waiting=true;while(!token.isCancelled())std::this_thread::sleep_for(1ms);token.throwIfCancelled();}
        return {"ANSWER",{}};
    }
    int count(){std::lock_guard lock(mutex);return requests.size();}
    std::string lastText(){std::lock_guard lock(mutex);std::string result;for(const auto& m:requests.back().messages)result+=m.text+'\n';return result;}
};
struct Host {
    agent_ctest::Workspace root;std::shared_ptr<Model> model=std::make_shared<Model>();a::EngineOptions config{.decision={.enabled=false}};
    Host(){config.sessionsDirectory=root.join("sessions");config.compaction.automatic=false;config.projectContext.enabled=false;}
    std::unique_ptr<a::Engine> engine(){return std::make_unique<a::Engine>(model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(),config);}
};
}
class AsyncHooksTests final {
public:
    void queuedWakeCancellationDoesNotWaitForAnUnrelatedModelRun() {
        Host host;host.config.maxConcurrentRuns=1;host.config.maxQueuedRuns=1;
        a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease+"; exit 2"},{"asyncRewake",true},{"once",true}},"Stop"),options(host.root.path()));
        host.config.hooks={hooks.callback()};auto engine=host.engine();
        const auto first=engine->createSession("test",host.root.path()).id,other=engine->createSession("test",host.root.path()).id;
        CTEST_COMPARE(engine->run({first,"first"}).result.get().status,a::RunStatus::Completed);
        host.model->block=true;auto blocker=engine->run({other,"hold"});CTEST_WAIT_VERIFY(host.model->waiting.load(),3000);
        write(host.root.join("release"));CTEST_WAIT_COMPARE_TIMEOUT(engine->hookStatus(first)["wake_run"].object()["state"],ii::json::Item("queued"),3000);
        CTEST_CHECK(engine->cancelHooks(first)["wake_run_cancel_requested"].flag());
        CTEST_COMPARE(engine->hookStatus(first)["wake_run"].object()["state"],"cancelled");
        CTEST_CHECK(blocker.result.wait_for(0ms)!=std::future_status::ready);blocker.cancel();engine->close();
    }
    void asyncTimeoutMetadataDoesNotReplaceTheCommandDeadline() {
        agent_ctest::Workspace root;
        a::CommandHooks hooks(settings({{"type","command"},{"command","printf '%s\\n' '{\"async\":true,\"asyncTimeout\":1}'; sleep .12; printf '%s\\n' '{\"systemMessage\":\"AFTER_METADATA_TIMEOUT\"}'"},{"timeout",2}}),options(root.path()));
        (void)hooks.callback()(input(),{});
        CTEST_WAIT_VERIFY(!hooks.asyncResults().empty()&&hooks.asyncResults()[0].object()["state"]!="running",3000);
        const auto record=hooks.asyncResults()[0].object();CTEST_COMPARE(record["async_timeout_ms"].int32(),1);
        CTEST_COMPARE(record["state"],"completed");CTEST_COMPARE(record["text"],"AFTER_METADATA_TIMEOUT");
        a::CommandHooks timeout(settings({{"type","command"},{"command","sleep 2"},{"async",true},{"timeout",0.04}}),options(root.path()));
        (void)timeout.callback()(input(),{});
        CTEST_WAIT_VERIFY(!timeout.asyncResults().empty()&&timeout.asyncResults()[0].object()["state"]!="running",3000);
        CTEST_COMPARE(timeout.asyncResults()[0].object()["error_code"],"timeout");
    }
    void engineSessionEndIsForcedSynchronousEvenWhenConfiguredAsync() {
        Host host;const auto command="cat > ending.json; sleep .05; touch ended";
        a::CommandHooks hooks(settings({{"type","command"},{"command",command},{"async",true}},"SessionEnd"),options(host.root.path()));
        host.config.hooks={hooks.callback()};auto engine=host.engine();const auto id=engine->createSession("test",host.root.path()).id;
        CTEST_COMPARE(engine->run({id,"first"}).result.get().status,a::RunStatus::Completed);
        const auto ended=engine->endSession(id);CTEST_CHECK(ended["ended"].flag());CTEST_CHECK(agent_ctest::exists(host.root.join("ended")));
        CTEST_CHECK(hooks.asyncResults().empty());CTEST_CHECK(ended["async_hooks"].array().empty());
    }
    void subagentStartCompletionIsDeliveredWithinTheChildLifetime() {
        Host host;const auto work=host.root.join("work");iiFileProvider::fsio::ensureDirectory(work);
        a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease},{"async",true}},"SubagentStart"),options(work));
        host.config.hooks={hooks.callback(),[&](const a::HookInput& input,const CancellationToken& token) {
            if(input.kind==a::HookKind::BeforeModel) {
                write(work+"/release");const auto deadline=std::chrono::steady_clock::now()+3s;
                for(;;) {
                    token.throwIfCancelled();const auto records=input.modelContext->executionContext.asyncHooks->status();
                    if(!records.empty()&&records[0].object()["state"]!="running")break;
                    if(std::chrono::steady_clock::now()>deadline)throw std::runtime_error("Child hook did not finish");
                    std::this_thread::sleep_for(1ms);
                }
            }return a::HookResult{};
        }};
        a::SubagentOptions config;config.workingDirectory=work;config.stateDirectory=host.root.join("children");
        a::Subagents children(host.model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(),host.config,config);
        const auto parent=a::SessionStore(host.config.sessionsDirectory).create("test","",work);
        a::ToolContext context{parent.id,"run",work};context.sessionSnapshot=std::make_shared<a::Session>(parent);
        const auto result=children.run(context,{{"prompt","first"}});
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(host.model->lastText().contains("BACKGROUND_CONTEXT"));CTEST_CHECK(hooks.asyncResults().empty());
    }
    void wakeDoesNotInheritOneRunToolGrants() {
        class WritesOnWake final:public a::Model {
            int count=0;
            a::ModelReply generate(const a::ModelRequest&,const CancellationToken&,const TextCallback&) override {
                if(++count==2)return {{},{{"write","Write",{{"path","forbidden.txt"},{"content","LEAK"}}}}};
                return {"ANSWER",{}};
            }
        };
        Host host;auto registry=std::make_shared<a::ToolRegistry>();
        a::registerWorkspaceTools(*registry,host.root.path());
        a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease+"; exit 2"},{"asyncRewake",true},{"once",true}},"Stop"),options(host.root.path()));
        std::atomic_int asks=0;host.config.hooks={hooks.callback()};host.config.permission=[&](const auto&,const auto&,const auto&){++asks;return false;};
        auto engine=std::make_unique<a::Engine>(std::make_shared<WritesOnWake>(),registry,std::make_shared<a::RulePolicy>(),host.config);
        const auto id=engine->createSession("test",host.root.path()).id;a::RunRequest request{id,"first"};request.allowedTools={"Write"};
        CTEST_COMPARE(engine->run(request).result.get().status,a::RunStatus::Completed);write(host.root.join("release"));
        CTEST_WAIT_COMPARE_TIMEOUT(engine->hookStatus(id)["wake_run"].object()["state"],ii::json::Item("completed"),3000);
        CTEST_CHECK(!agent_ctest::exists(host.root.join("forbidden.txt")));CTEST_COMPARE(asks.load(),1);
    }
    void apiControlsAreAuthenticatedAndUseReservedCapacity() {
        Host host;const std::string first(48,'a'),second(48,'b');a::ApiOptions config{.engine={.decision={.enabled=false}}};
        config.workingDirectory=host.root.join("work");iiFileProvider::fsio::ensureDirectory(config.workingDirectory);
        config.stateDirectory=host.root.join("private");config.clientTokens={{"society",first},{"dreamscapes",second}};
        config.engine=host.config;config.engine.sessionsDirectory.clear();config.maxConcurrentRequests=1;config.maxQueuedRequests=0;
        a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease},{"async",true}},"Stop"),options(config.workingDirectory));
        config.engine.hooks={hooks.callback()};a::Api api(host.model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(),config);
        auto call=[&](const std::string& method,const ii::json::Object& args={},const std::string& token=std::string()) {
            auto handle=api.dispatch(method,args,token.empty()?first:token);
            if(handle.result.wait_for(3s)!=std::future_status::ready)throw std::runtime_error("API timeout");return handle.result.get().object();
        };
        const auto id=call("agent.sessions.create",{{"model","test"}})["session_id"].text();
        CTEST_COMPARE(call("agent.run",{{"session_id",id},{"prompt","first"}})["status"],"completed");
        const auto record=call("agent.hooks.status",{{"session_id",id}})["hooks"].array()[0].object();CTEST_COMPARE(record["state"],"running");
        CTEST_THROWS(Error,call("agent.hooks.status",{{"session_id",id}},second));
        CTEST_THROWS(Error,call("agent.hooks.cancel",{{"session_id",id}},second));
        host.model->block=true;auto running=api.dispatch("agent.run",{{"session_id",id},{"prompt","hold"}},first);
        CTEST_WAIT_VERIFY(host.model->waiting.load(),3000);
        CTEST_COMPARE(call("agent.hooks.cancel",{{"session_id",id},{"hook_id",record["hook_id"]}})["cancelled_hooks"].int32(),1);
        CTEST_WAIT_COMPARE_TIMEOUT(call("agent.hooks.status",{{"session_id",id}})["hooks"].array()[0].object()["state"],ii::json::Item("cancelled"),3000);
        CTEST_CHECK(api.isControlMethod("agent.hooks.status"));CTEST_CHECK(api.isControlMethod("agent.hooks.cancel"));
        running.cancellation.cancel();api.close();
    }
    void directMcpHooksBelongToTheConnectionAndCloseCancelsThem() {
        for(const bool engineEnabled:{false,true}) {
        Host host;auto registry=std::make_shared<a::ToolRegistry>();
        a::Tool tool;tool.definition={"Echo","Echo",{{"type","object"}}, {},true,true};
        tool.execute=[](const ii::json::Object&,const a::ToolContext&){return a::ToolResult{"observed"};};registry->add(tool);
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);auto engine=std::make_shared<a::Engine>(host.model,registry,policy,host.config);
        a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease},{"async",true}}),options(host.root.path()));
        a::McpServerOptions config;if(engineEnabled)config.engine=engine;config.model="test";config.workingDirectory=host.root.path();config.tools.hooks={hooks.callback()};
        auto server=a::mcpServerOptions(registry,policy,config);
        mcp::ServerRequestContext first,second;first.sessionId="first";second.sessionId="second";
        const auto result=server.handlers["tools/call"]({{"name","Echo"},{"arguments",ii::json::Object{}}},first);CTEST_CHECK(!result["isError"].flag());
        auto status=[&]{return server.controlHandlers["iisacc/hooks/status"]({},first);};
        const auto records=status()["hooks"].array();CTEST_COMPARE(records.size(),1);CTEST_COMPARE(records[0].object()["state"],"running");
        CTEST_COMPARE(server.controlHandlers["iisacc/hooks/status"]({},second)["hooks"].array().size(),0);
        CTEST_THROWS(Error,server.controlHandlers["iisacc/hooks/cancel"]({{"hook_id",records[0].object()["hook_id"]}},second));
        CTEST_THROWS(mcp::RpcError,server.controlHandlers["iisacc/hooks/status"]({{"session_id",status()["session_id"]}},second));
        CTEST_WAIT_VERIFY(agent_ctest::exists(host.root.join("ready")),3000);server.onClosed("first");
        write(host.root.join("release"));agent_ctest::processFor(80);CTEST_CHECK(!agent_ctest::exists(host.root.join("completed")));
        engine->close();
        }
    }
    void automaticWakeCanBeCancelledAfterTheOriginalHandleCompleted() {
        Host host;a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease+"; exit 2"},{"asyncRewake",true},{"once",true}},"Stop"),options(host.root.path()));
        host.config.hooks={hooks.callback()};auto engine=host.engine();const auto id=engine->createSession("test",host.root.path()).id;
        CTEST_COMPARE(engine->run({id,"first"}).result.get().status,a::RunStatus::Completed);
        host.model->block=true;write(host.root.join("release"));CTEST_WAIT_VERIFY(host.model->waiting.load(),3000);
        CTEST_CHECK(engine->cancelHooks(id)["wake_run_cancel_requested"].flag());
        CTEST_WAIT_COMPARE_TIMEOUT(engine->hookStatus(id)["wake_run"].object()["state"],ii::json::Item("cancelled"),3000);
        CTEST_CHECK(engine->hookStatus(id)["wake_disabled"].flag());engine->close();
    }
    void automaticWakeChainsAreBoundedAndRetainPendingContext() {
        Host host;host.config.maxAsyncHookWakeRuns=2;
        a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease+"; exit 2"},{"asyncRewake",true}},"Stop"),options(host.root.path()));
        host.config.hooks={hooks.callback()};auto engine=host.engine();const auto id=engine->createSession("test",host.root.path()).id;
        a::RunRequest request{id,"first"};request.maxTurns=1;
        CTEST_COMPARE(engine->run(request).result.get().status,a::RunStatus::Completed);write(host.root.join("release"));
        CTEST_WAIT_VERIFY(!engine->hookStatus(id)["wake_error"].text().empty(),5000);
        CTEST_COMPARE(engine->hookStatus(id)["wake_runs"].int32(),2);CTEST_COMPARE(host.model->count(),3);
        CTEST_COMPARE(engine->queuedInputs(id)["count"].int32(),1);engine->close();
    }
    void engineQueuesCompletionForOnlyItsOwningSessionWithoutWaking() {
        Host host;a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease},{"async",true},{"once",true}},"Stop"),options(host.root.path()));
        host.config.hooks={hooks.callback()};auto engine=host.engine();
        const auto id=engine->createSession("model://test",host.root.path()).id;
        const auto other=engine->createSession("model://test",host.root.path()).id;
        CTEST_COMPARE(engine->run({id,"first"}).result.get().status,a::RunStatus::Completed);
        write(host.root.join("release"));
        CTEST_WAIT_COMPARE_TIMEOUT(engine->queuedInputs(id)["count"].int32(),1,3000);
        CTEST_COMPARE(engine->queuedInputs(other)["count"].int32(),0);CTEST_COMPARE(host.model->count(),1);
        CTEST_COMPARE(engine->run({id,"second"}).result.get().status,a::RunStatus::Completed);
        CTEST_CHECK(host.model->lastText().contains("BACKGROUND_CONTEXT"));CTEST_COMPARE(engine->queuedInputs(id)["count"].int32(),0);
    }
    void engineRewakesAnIdleSessionAfterItsOriginalRunFinished() {
        Host host;a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease+"; printf REWAKE_CONTEXT >&2; exit 2"},{"asyncRewake",true},{"once",true}},"Stop"),options(host.root.path()));
        host.config.hooks={hooks.callback()};auto engine=host.engine();const auto id=engine->createSession("model://test",host.root.path()).id;
        CTEST_COMPARE(engine->run({id,"first"}).result.get().status,a::RunStatus::Completed);CTEST_COMPARE(host.model->count(),1);
        write(host.root.join("release"));CTEST_WAIT_COMPARE_TIMEOUT(host.model->count(),2,3000);
        CTEST_CHECK(host.model->lastText().contains("REWAKE_CONTEXT"));engine->close();
        CTEST_COMPARE(engine->session(id).messages.size(),4);
    }
    void endingASessionCancelsItsBackgroundHookBeforeReturning() {
        Host host;a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease},{"async",true}},"Stop"),options(host.root.path()));
        host.config.hooks={hooks.callback()};auto engine=host.engine();const auto id=engine->createSession("model://test",host.root.path()).id;
        CTEST_COMPARE(engine->run({id,"first"}).result.get().status,a::RunStatus::Completed);
        CTEST_WAIT_VERIFY(agent_ctest::exists(host.root.join("ready")),3000);engine->endSession(id);
        write(host.root.join("release"));agent_ctest::processFor(80);CTEST_CHECK(!agent_ctest::exists(host.root.join("completed")));
        CTEST_COMPARE(engine->queuedInputs(id)["count"].int32(),0);
    }
    void completionsCarryOnlyContextAndCannotApplyLateControl() {
        agent_ctest::Workspace root;
        const std::string command="printf '%s\\n' '{\"continue\":false,\"decision\":\"block\",\"systemMessage\":\"SYSTEM_CONTEXT\",\"hookSpecificOutput\":{\"hookEventName\":\"PostToolUse\",\"additionalContext\":\"EXTRA_CONTEXT\",\"updatedMCPToolOutput\":\"TOO_LATE\"}}'";
        a::CommandHooks hooks(settings({{"type","command"},{"command",command},{"async",true}}),options(root.path()));
        const auto result=hooks.callback()(input(),{});CTEST_CHECK(!result.block&&!result.stop&&!result.updatedMCPToolOutput);CTEST_CHECK(result.feedback.empty());
        CTEST_WAIT_VERIFY(!hooks.asyncResults("session").empty()&&hooks.asyncResults("session")[0].object()["state"]!="running",3000);
        const auto records=hooks.asyncResults("session",true);CTEST_COMPARE(records.size(),1);const auto record=records[0].object();
        CTEST_COMPARE(record["text"],"SYSTEM_CONTEXT\nEXTRA_CONTEXT");CTEST_COMPARE(record["state"],"completed");CTEST_CHECK(!record["wake"].flag());
        CTEST_CHECK(hooks.asyncResults("session").empty());CTEST_CHECK(!record.contains("command"));
    }
    void asyncRewakeOnlyRequestsWakeForExitTwo() {
        agent_ctest::Workspace root;
        for(const int code:{0,1,2}) {
            a::CommandHooks hooks(settings({{"type","command"},{"command",std::format("printf OUT; printf ERR >&2; exit {}",code)},{"asyncRewake",true}},"Stop"),options(root.path()));
            auto event=input();event.kind=a::HookKind::Stop;
            const auto result=hooks.callback()(event,{});CTEST_CHECK(!result.block&&!result.stop);
            CTEST_WAIT_VERIFY(!hooks.asyncResults().empty()&&hooks.asyncResults()[0].object()["state"]!="running",3000);
            const auto record=hooks.asyncResults()[0].object();CTEST_COMPARE(record["exit_code"].int32(),code);CTEST_COMPARE(record["wake"].flag(),code==2);
            if(code==2){CTEST_CHECK(record["text"].text().ends_with("ERR"));CTEST_CHECK(!record["text"].text().contains("OUT"));}
            else CTEST_CHECK(record["text"].text().empty());
        }
    }
    void isolatedScopeOwnsDeliveryAndHardCancellation() {
        agent_ctest::Workspace root;ii::json::Array delivered;
        auto scope=std::make_shared<a::AsyncHookScope>([&](const ii::json::Object& value){delivered.push_back(value);});
        a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease},{"async",true}}),options(root.path()));
        auto context=std::make_shared<a::ModelHookContext>();context->executionContext.asyncHooks=scope;
        CancellationToken hard,interrupted;context->executionContext.hookCancellation=hard;
        auto event=input();event.modelContext=context;
        (void)hooks.callback()(event,interrupted);CTEST_WAIT_VERIFY(agent_ctest::exists(root.join("ready")),3000);
        interrupted.cancel();agent_ctest::processFor(40);CTEST_COMPARE(scope->status()[0].object()["state"],"running");
        hard.cancel();CTEST_WAIT_COMPARE_TIMEOUT(scope->status()[0].object()["state"],ii::json::Item("cancelled"),3000);
        scope->close();CTEST_CHECK(delivered.empty());CTEST_CHECK(hooks.asyncResults().empty());CTEST_CHECK(!agent_ctest::exists(root.join("completed")));
    }
    void forceSynchronousConsumesAnAsyncHeaderAndFinalDecision() {
        agent_ctest::Workspace root;
        auto context=std::make_shared<a::ModelHookContext>();context->executionContext.forceSynchronousHooks=true;
        auto event=input();event.modelContext=context;
        const std::string command="printf '%s\\n' '{\"async\":true}' '{\"continue\":false,\"stopReason\":\"SYNC_STOP\"}'";
        a::CommandHooks hooks(settings({{"type","command"},{"command",command},{"async",true}}),options(root.path()));
        const auto result=hooks.callback()(event,{});CTEST_CHECK(result.stop);CTEST_COMPARE(result.stopReason,"SYNC_STOP");CTEST_CHECK(hooks.asyncResults().empty());
    }
    void capacityAndOnceStayBoundedWhileTheCommandIsRunning() {
        agent_ctest::Workspace root;auto config=options(root.path());config.maxConcurrentProcesses=1;config.maxAsyncRecords=1;
        a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease},{"async",true},{"once",true}}),config);
        (void)hooks.callback()(input(),{});CTEST_WAIT_VERIFY(agent_ctest::exists(root.join("ready")),3000);
        CTEST_CHECK(hooks.callback()(input(),{}).diagnostics.empty());
        auto other=input();other.sessionId="other";const auto denied=hooks.callback()(other,{});
        CTEST_COMPARE(denied.diagnostics.back().object()["error_code"],"queue_full");CTEST_CHECK(hooks.asyncResults("other").empty());
        hooks.close();CTEST_COMPARE(hooks.asyncResults("session")[0].object()["state"],"cancelled");
    }
    void configuredAsyncReturnsBeforeWorkFinishesAndDeliversStdin() {
        agent_ctest::Workspace root;
        try {
            a::CommandHooks hooks(settings({{"type","command"},{"command",waitForRelease},{"async",true}}),options(root.path()));
            CancellationToken token;auto pending=std::async(std::launch::async,[&]{return hooks.callback()(input(),token);});
            struct Cancel {CancellationToken token;~Cancel(){token.cancel();}} cancel{token};
            CTEST_CHECK(pending.wait_for(3s)==std::future_status::ready);const auto result=pending.get();
            CTEST_CHECK(!result.block&&!result.stop);CTEST_CHECK(result.feedback.empty());
            CTEST_WAIT_VERIFY(agent_ctest::exists(root.join("ready")),3000);
            CTEST_CHECK(!agent_ctest::exists(root.join("completed")));
            iiFileProvider::native::Device stdinFile(false); const auto stdinFilePathForIO=iiFileProvider::fsio::path(root.join("input.json"));CTEST_CHECK(agent_files::openRead(stdinFile,stdinFilePathForIO));const auto bytes=agent_files::read(stdinFile,stdinFile.size());
            CTEST_CHECK(bytes.ends_with('\n'));const auto body=ii::json::read_document(bytes).value_or(ii::json::Item{}).object();
            CTEST_COMPARE(body["session_id"],"session");CTEST_COMPARE(body["hook_event_name"],"PostToolUse");CTEST_COMPARE(body["tool_use_id"],"call");
            CTEST_COMPARE(body["tool_response"].object()["text"],"observed");
            write(root.join("release"));CTEST_WAIT_VERIFY(agent_ctest::exists(root.join("completed")),3000);
        }catch(const Error& error){agent_ctest::fail(__FILE__, __LINE__, error.what());}
    }
    void firstLineAsyncHandshakeReturnsWhileProcessRemainsLive() {
        agent_ctest::Workspace root;
        a::CommandHooks hooks(settings({{"type","command"},{"command","printf '%s\\n' '{\"async\":true}'; "+waitForRelease}}),options(root.path()));
        CancellationToken token;auto pending=std::async(std::launch::async,[&]{return hooks.callback()(input(),token);});
        struct Cancel {CancellationToken token;~Cancel(){token.cancel();}} cancel{token};
        CTEST_CHECK(pending.wait_for(3s)==std::future_status::ready);const auto result=pending.get();
        CTEST_CHECK(!result.block&&!result.stop);CTEST_CHECK(result.feedback.empty());
        CTEST_WAIT_VERIFY(agent_ctest::exists(root.join("ready")),3000);CTEST_CHECK(!agent_ctest::exists(root.join("completed")));
        write(root.join("release"));CTEST_WAIT_VERIFY(agent_ctest::exists(root.join("completed")),3000);
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    AsyncHooksTests tests;
    runner.run("queuedWakeCancellationDoesNotWaitForAnUnrelatedModelRun", [&] { tests.queuedWakeCancellationDoesNotWaitForAnUnrelatedModelRun(); });
    runner.run("asyncTimeoutMetadataDoesNotReplaceTheCommandDeadline", [&] { tests.asyncTimeoutMetadataDoesNotReplaceTheCommandDeadline(); });
    runner.run("engineSessionEndIsForcedSynchronousEvenWhenConfiguredAsync", [&] { tests.engineSessionEndIsForcedSynchronousEvenWhenConfiguredAsync(); });
    runner.run("subagentStartCompletionIsDeliveredWithinTheChildLifetime", [&] { tests.subagentStartCompletionIsDeliveredWithinTheChildLifetime(); });
    runner.run("wakeDoesNotInheritOneRunToolGrants", [&] { tests.wakeDoesNotInheritOneRunToolGrants(); });
    runner.run("apiControlsAreAuthenticatedAndUseReservedCapacity", [&] { tests.apiControlsAreAuthenticatedAndUseReservedCapacity(); });
    runner.run("directMcpHooksBelongToTheConnectionAndCloseCancelsThem", [&] { tests.directMcpHooksBelongToTheConnectionAndCloseCancelsThem(); });
    runner.run("automaticWakeCanBeCancelledAfterTheOriginalHandleCompleted", [&] { tests.automaticWakeCanBeCancelledAfterTheOriginalHandleCompleted(); });
    runner.run("automaticWakeChainsAreBoundedAndRetainPendingContext", [&] { tests.automaticWakeChainsAreBoundedAndRetainPendingContext(); });
    runner.run("engineQueuesCompletionForOnlyItsOwningSessionWithoutWaking", [&] { tests.engineQueuesCompletionForOnlyItsOwningSessionWithoutWaking(); });
    runner.run("engineRewakesAnIdleSessionAfterItsOriginalRunFinished", [&] { tests.engineRewakesAnIdleSessionAfterItsOriginalRunFinished(); });
    runner.run("endingASessionCancelsItsBackgroundHookBeforeReturning", [&] { tests.endingASessionCancelsItsBackgroundHookBeforeReturning(); });
    runner.run("completionsCarryOnlyContextAndCannotApplyLateControl", [&] { tests.completionsCarryOnlyContextAndCannotApplyLateControl(); });
    runner.run("asyncRewakeOnlyRequestsWakeForExitTwo", [&] { tests.asyncRewakeOnlyRequestsWakeForExitTwo(); });
    runner.run("isolatedScopeOwnsDeliveryAndHardCancellation", [&] { tests.isolatedScopeOwnsDeliveryAndHardCancellation(); });
    runner.run("forceSynchronousConsumesAnAsyncHeaderAndFinalDecision", [&] { tests.forceSynchronousConsumesAnAsyncHeaderAndFinalDecision(); });
    runner.run("capacityAndOnceStayBoundedWhileTheCommandIsRunning", [&] { tests.capacityAndOnceStayBoundedWhileTheCommandIsRunning(); });
    runner.run("configuredAsyncReturnsBeforeWorkFinishesAndDeliversStdin", [&] { tests.configuredAsyncReturnsBeforeWorkFinishesAndDeliversStdin(); });
    runner.run("firstLineAsyncHandshakeReturnsWhileProcessRemainsLive", [&] { tests.firstLineAsyncHandshakeReturnsWhileProcessRemainsLive(); });
    return runner.result();
}
