#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include <algorithm>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <memory>
#include <AgentFiles.h>
#include "native_link.h"
#include "iiMultimodalAgent/agent/Subagents.h"
#include "iiMultimodalAgent/agent/ShellTasks.h"
#include "iiMultimodalAgent/agent/PermissionSettings.h"
#include "CTestSupport.h"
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
    std::function<a::ModelReply(const a::ModelRequest&, const CancellationToken&)> next;
    a::ModelReply generate(const a::ModelRequest& r, const CancellationToken& t, const TextCallback&) override { return next(r,t); }
};
struct Host {
    agent_ctest::Workspace root;
    std::string workspace = root.join("workspace");
    std::shared_ptr<Model> model = std::make_shared<Model>();
    std::shared_ptr<a::ToolRegistry> registry = std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::PermissionPolicy> policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    a::EngineOptions engineOptions{.decision={.enabled=false}};
    a::SubagentOptions options;
    Host() {
        iiFileProvider::fsio::ensureDirectory(workspace); engineOptions.sessionsDirectory = root.join("parent-sessions");
        engineOptions.compaction.automatic = false; engineOptions.projectContext.enabled = false;
        options.workingDirectory = workspace; options.stateDirectory = root.join("children");
    }
    a::Session parent() { return a::SessionStore(engineOptions.sessionsDirectory).create("local", "parent system", workspace); }
    a::ToolContext context(const a::Session& s) {
        a::ToolContext c{s.id,"parent-run",workspace,{}, {}}; c.sessionSnapshot = std::make_shared<a::Session>(s); return c;
    }
    std::shared_ptr<a::Subagents> start() { return std::make_shared<a::Subagents>(model,registry,policy,engineOptions,options); }
};
}
class SubagentTests final {
public:
    void runtimePermissionsAreInheritedAtAdmissionAndRefreshedOnResume() {
        Host h;a::PermissionSettingsOptions options;options.workingDirectory=h.workspace;
        auto policy=std::make_shared<a::SettingsPermissionPolicy>(options);h.policy=policy;a::registerWorkspaceTools(*h.registry,h.workspace);
        a::SubagentDefinition writer;writer.name="writer";writer.description="writer";writer.tools={"Write"};h.options.definitions={writer};
        const auto parent=h.parent();const auto context=h.context(parent);
        const ii::json::Object grant{{"type","addRules"},{"destination","session"},{"behavior","allow"},{"rules",ii::json::Array{ii::json::Object{{"toolName","Write"},{"ruleContent","/child*.txt"}}}}};
        policy->applyUpdates({grant},context);bool revoke=true,denied=false;std::string path="child1.txt";
        h.model->next=[&](const auto& request,const auto&) {
            if(request.messages.back().role==a::MessageRole::Tool){denied=request.messages.back().isError;return a::ModelReply{denied?"DENIED":"DONE"};}
            if(revoke){auto remove=grant;remove["type"]="removeRules";policy->applyUpdates({remove},context);revoke=false;}
            return a::ModelReply{{},{{"write-"+path,"Write",{{"path",path},{"content","INHERITED"}}}}};
        };
        auto agents=h.start();const auto first=agents->run(context,{{"prompt","write"},{"subagent_type","writer"}});
        CTEST_CHECK_MESSAGE(!first.isError,(first.text).c_str());CTEST_CHECK(!denied);CTEST_CHECK(agent_ctest::exists(h.workspace+"/child1.txt"));
        const auto child=first.data["session_id"].text();
        CTEST_CHECK(!child.empty());
        CTEST_COMPARE(policy->decide({"Write"},{{"path","child2.txt"}},{child,{},h.workspace}).behavior,a::PermissionBehavior::Ask);
        path="child2.txt";const auto resumed=agents->run(context,{{"prompt","write again"},{"resume",first.data["agentId"]}});
        CTEST_CHECK_MESSAGE(!resumed.isError,ii::json::serialize(resumed.data).data());CTEST_CHECK(denied);CTEST_CHECK(!agent_ctest::exists(h.workspace+"/child2.txt"));
    }
    void allPendingCompletionsOfAResumedBackgroundChildAreTransferred() {
        Host h;h.model->next=[](const auto&,const auto&){return a::ModelReply{"DONE"};};auto agents=h.start();
        const auto old=h.parent(),next=h.parent();
        const auto id=agents->run(h.context(old),{{"prompt","first"},{"run_in_background",true}}).data["agentId"].text();
        CTEST_CHECK(agents->output(old.id,id,true)["finished"].flag());
        agents->run(h.context(old),{{"prompt","second"},{"resume",id},{"run_in_background",true}});
        CTEST_CHECK(agents->output(old.id,id,true)["finished"].flag());
        a::InputQueue queue(h.engineOptions.sessionsDirectory+"/inputs");CTEST_COMPARE(queue.snapshot(old.id)["count"],2);
        CTEST_COMPARE(agents->transferSession(old.id,next.id),ii::json::Array{id});
        CTEST_COMPARE(queue.snapshot(old.id)["count"],0);CTEST_COMPARE(queue.snapshot(next.id)["count"],2);
        queue.deliver(next.id,true,256,[](const ii::json::Object&){});
        agents->run(h.context(next),{{"prompt","third"},{"resume",id},{"run_in_background",true}});
        const auto result=agents->output(next.id,id,true);CTEST_COMPARE(result["notification_refs"].array().size(),1);
        CTEST_COMPARE(queue.snapshot(next.id)["count"],1);
    }
    void interruptedNotificationTransferCanBeRetriedAndRecoveredAfterReopen() {
        Host h;h.engineOptions.inputQueue.maxPending=1;h.model->next=[](const auto&,const auto&){return a::ModelReply{"DONE"};};
        auto agents=h.start();const auto old=h.parent(),next=h.parent(),last=h.parent();
        const auto id=agents->run(h.context(old),{{"prompt","complete"},{"run_in_background",true}}).data["agentId"].text();
        CTEST_CHECK(agents->output(old.id,id,true)["finished"].flag());a::InputQueue queue(h.engineOptions.sessionsDirectory+"/inputs",h.engineOptions.inputQueue);
        auto full=queue.enqueue(next.id,{{"text","full"}})["input"].object();
        CTEST_THROWS(Error,agents->transferSession(old.id,next.id));
        CTEST_COMPARE(agents->list(next.id).size(),1);CTEST_CHECK(agents->list(old.id).empty());CTEST_COMPARE(queue.snapshot(old.id)["count"],1);
        queue.remove(next.id,full["id"].text());CTEST_COMPARE(agents->transferSession(old.id,next.id),ii::json::Array{id});
        CTEST_COMPARE(queue.snapshot(old.id)["count"],0);CTEST_COMPARE(queue.snapshot(next.id)["count"],1);
        full=queue.enqueue(last.id,{{"text","full"}})["input"].object();
        CTEST_THROWS(Error,agents->transferSession(next.id,last.id));agents->close();agents.reset();
        queue.remove(last.id,full["id"].text());agents=h.start();CTEST_COMPARE(agents->list(last.id).size(),1);
        CTEST_COMPARE(queue.snapshot(next.id)["count"],0);CTEST_COMPARE(queue.snapshot(last.id)["count"],1);
        CTEST_CHECK(!agents->output(last.id,id).contains("notification_transfer_error"));
    }
    void deliveryPreparationCanInspectChildrenWhileTransferWaits() {
        Host h;h.model->next=[](const auto&,const auto&){return a::ModelReply{"DONE"};};
        auto agents=h.start();const auto old=h.parent(),next=h.parent();
        const auto id=agents->run(h.context(old),{{"prompt","complete"},{"run_in_background",true}}).data["agentId"].text();
        CTEST_CHECK(agents->output(old.id,id,true)["finished"].flag());a::InputQueue queue(h.engineOptions.sessionsDirectory+"/inputs");
        std::atomic_bool entered=false,inspect=false;
        auto delivery=std::async(std::launch::async,[&]{return queue.deliver(old.id,true,1,[&](const ii::json::Object&) {
            entered=true;const auto deadline=std::chrono::steady_clock::now()+2s;
            while(!inspect&&std::chrono::steady_clock::now()<deadline)std::this_thread::sleep_for(1ms);
            if(agents->list(next.id).size()!=1)throw std::runtime_error("Transfer did not publish the new owner");return ii::json::Object{};
        },[](const auto&,const auto&){return true;});});
        CTEST_WAIT_DEFAULT(entered.load());auto transfer=std::async(std::launch::async,[&]{return agents->transferSession(old.id,next.id);});
        CTEST_WAIT_COMPARE(agents->list(next.id).size(),1);inspect=true;
        CTEST_COMPARE(delivery.wait_for(1s),std::future_status::ready);CTEST_COMPARE(delivery.get(),1);
        CTEST_COMPARE(transfer.wait_for(1s),std::future_status::ready);CTEST_COMPARE(transfer.get(),ii::json::Array{id});
    }
    void backgroundChildrenAndPendingNotificationsFollowTheirNewOwner() {
        Host h;std::atomic_bool entered=false,release=false;int executions=0;
        h.model->next=[&](const auto& request,const CancellationToken& token) {
            ++executions;
            if(request.messages.back().text=="wait") {entered=true;while(!release&&!token.isCancelled())std::this_thread::sleep_for(1ms);token.throwIfCancelled();}
            return a::ModelReply{"CHILD_FINISHED"};
        };
        auto agents=h.start();const auto old=h.parent(),next=h.parent(),third=h.parent();
        const auto complete=agents->run(h.context(old),{{"prompt","complete"},{"run_in_background",true}}).data["agentId"].text();
        CTEST_CHECK(agents->output(old.id,complete,true)["finished"].flag());
        const auto foreground=agents->run(h.context(old),{{"prompt","foreground"}}).data["agentId"].text();
        const auto running=agents->run(h.context(old),{{"prompt","wait"},{"run_in_background",true}}).data["agentId"].text();
        CTEST_WAIT_VERIFY(entered.load(),3000);
        const auto ids=agents->transferSession(old.id,next.id);CTEST_COMPARE(ids.size(),2);CTEST_CHECK(std::ranges::contains(ids, complete));CTEST_CHECK(std::ranges::contains(ids, running));
        CTEST_COMPARE(agents->list(old.id).size(),1);CTEST_COMPARE(agents->list(old.id).front().object()["agentId"],foreground);
        CTEST_THROWS(Error,agents->output(old.id,running));
        a::InputQueue queue(h.engineOptions.sessionsDirectory+"/inputs");
        CTEST_COMPARE(queue.snapshot(old.id)["count"].int32(),0);CTEST_COMPARE(queue.snapshot(next.id)["count"].int32(),1);
        const auto notice=queue.snapshot(next.id)["inputs"].array().front().object();
        CTEST_COMPARE(agents->transferSession(next.id,third.id).size(),2);
        CTEST_COMPARE(queue.snapshot(next.id)["count"].int32(),0);CTEST_COMPARE(queue.snapshot(third.id)["inputs"].array().front().object()["id"],notice["id"]);
        release=true;const auto result=agents->output(third.id,running,true);CTEST_COMPARE(result["status"],"completed");
        CTEST_COMPARE(executions,3);CTEST_COMPARE(queue.snapshot(third.id)["count"].int32(),2);
        agents->close();agents.reset();agents=h.start();CTEST_COMPARE(agents->list(third.id).size(),2);CTEST_COMPARE(agents->list(old.id).size(),1);
        CTEST_COMPARE(agents->output(third.id,running)["result"].object()["text"],"CHILD_FINISHED");
    }
    void childrenUseLiveAdditionalDirectoriesWithoutWideningToolScope() {
        Host h;const auto extra=h.root.join("shared");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(extra));CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(h.workspace+"/.claude"));
        auto configure=[&](bool enabled) {
            iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(h.workspace+"/.claude/settings.json");CTEST_CHECK(agent_files::openWrite(file,filePathForIO));
            agent_files::write(file,ii::json::serialize(ii::json::Object{{"permissions",ii::json::Object{{"additionalDirectories",enabled?ii::json::Array{"../shared"}:ii::json::Array{}},
                {"allow",ii::json::Array{"Write"}},{"defaultMode","dontAsk"}}}}));
        };
        configure(true);a::PermissionSettingsOptions p;p.workingDirectory=h.workspace;h.policy=std::make_shared<a::SettingsPermissionPolicy>(p);
        a::registerWorkspaceTools(*h.registry,h.workspace);h.engineOptions.projectContext.enabled=true;
        a::SubagentDefinition writer;writer.name="writer";writer.description="writer";writer.tools={"Write"};
        auto reader=writer;reader.name="reader";reader.readOnly=true;h.options.definitions={writer,reader};
        std::string target="../shared/first.txt";bool expectDirectories=true,denied=false;
        h.model->next=[&](const auto& request,const auto&) {
            bool found=false;for(const auto& message:request.messages)found|=message.metadata["iilocal.working_directories"].flag();
            if(found!=expectDirectories)throw std::runtime_error("Incorrect live working-directory prompt context");
            if(request.messages.back().role==a::MessageRole::Tool) {
                denied=request.messages.back().isError;
                if(!request.messages.back().metadata.field("iilocal.context_paths").array().empty())throw std::runtime_error("Additional directory expanded project instruction scope");
                return a::ModelReply{denied?"DENIED":"DONE",{}};
            }
            return a::ModelReply{{},{{"write","Write",{{"path",target},{"content","CHILD_SHARED_VALUE"}}}}};
        };
        auto agents=h.start();const auto parent=h.parent();
        auto result=agents->run(h.context(parent),{{"prompt","write"},{"subagent_type","writer"}});
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(!denied);CTEST_CHECK(agent_ctest::exists(extra+"/first.txt"));
        target="../shared/reader.txt";result=agents->run(h.context(parent),{{"prompt","write"},{"subagent_type","reader"}});
        CTEST_CHECK(!result.isError);CTEST_CHECK(denied);CTEST_CHECK(!agent_ctest::exists(extra+"/reader.txt"));
        configure(false);expectDirectories=false;target="../shared/revoked.txt";
        result=agents->run(h.context(parent),{{"prompt","write"},{"subagent_type","writer"}});
        CTEST_CHECK(!result.isError);CTEST_CHECK(denied);CTEST_CHECK(!agent_ctest::exists(extra+"/revoked.txt"));
    }
    void subagentHooksAreScopedAndCanRequireAnotherTurn() {
        Host h;int starts=0,stops=0,parentStops=0;std::string childId;std::shared_ptr<a::Subagents> agents;
        h.engineOptions.hooks.push_back([&](const a::HookInput& input,const CancellationToken&){
            if(input.kind==a::HookKind::SubagentStart){
                ++starts;childId=input.sessionId;
                if(input.context["agent_type"]!="general-purpose"||input.context["parent_session_id"].text().empty())throw std::runtime_error("missing lifecycle identity");
                // Safe reentrant inspection proves callbacks run outside owner locks.
                if(agents->list(input.context["parent_session_id"].text()).empty())throw std::runtime_error("hook before acceptance");
                return a::HookResult{false,"START_CONTEXT"};
            }
            if(input.kind==a::HookKind::SubagentStop){
                if(input.sessionId!=childId||input.context["stop_hook_active"].flag()!=(stops>0))throw std::runtime_error("incorrect stop context");
                ++stops;return a::HookResult{stops==1,"CONTINUE_FROM_HOOK"};
            }
            if(input.kind==a::HookKind::Stop)++parentStops;
            return a::HookResult{};
        });
        h.model->next=[](const auto& r,const auto&){
            bool start=false;for(const auto& m:r.messages)start|=m.text=="START_CONTEXT";
            if(!start)throw std::runtime_error("missing lifecycle context");
            return a::ModelReply{r.messages.back().text=="CONTINUE_FROM_HOOK"?"continued":"first",{}};
        };
        agents=h.start();auto result=agents->run(h.context(h.parent()),{{"prompt","perform"}});
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.data["result"].object()["text"],"continued");
        CTEST_COMPARE(starts,1);CTEST_COMPARE(stops,2);CTEST_COMPARE(parentStops,0);
        const auto transcript=a::SessionStore(h.options.stateDirectory+"/sessions").load(childId);
        bool saved=false;for(const auto& m:transcript.messages)saved|=m.text=="START_CONTEXT";CTEST_CHECK(saved);
    }
    void startHookVetoHasARecordedFailureAndNoModelExecution() {
        Host h;int modelCalls=0;h.model->next=[&](const auto&,const auto&){++modelCalls;return a::ModelReply{"unexpected",{}};};
        h.engineOptions.hooks.push_back([](const a::HookInput& input,const CancellationToken&){return a::HookResult{input.kind==a::HookKind::SubagentStart,"START_REJECTED"};});
        auto agents=h.start();const auto p=h.parent();const auto result=agents->run(h.context(p),{{"prompt","perform"}});
        CTEST_CHECK(result.isError);CTEST_COMPARE(modelCalls,0);CTEST_COMPARE(result.data["status"],"failed");
        CTEST_CHECK(result.data["result"].object()["error_message"].text().contains("START_REJECTED"));CTEST_COMPARE(agents->list(p.id).size(),1);
    }
    void profilePermissionModeCannotGrantParentDeniedActions() {
        for(const std::string mode:{"bypassPermissions","acceptEdits","dontAsk","plan"}) {
            Host h;int writes=0,asks=0;h.registry->add({{"Write","write",{{"type","object"}}},[&](const auto&,const auto&){++writes;return a::ToolResult{"bad"};}});
            h.policy=std::make_shared<a::RulePolicy>(mode=="plan"?a::PermissionMode::Bypass:a::PermissionMode::Default,
                (mode=="dontAsk"||mode=="plan")?std::vector<a::PermissionRule>{}:std::vector<a::PermissionRule>{{"Write",a::PermissionBehavior::Deny}});
            h.engineOptions.permission=[&](const auto&,const auto&,const auto&){++asks;return true;};
            a::SubagentDefinition profile;profile.permissionMode=mode;h.options.definitions={profile};
            h.model->next=[](const auto& r,const auto&){if(r.messages.back().role==a::MessageRole::Tool)return a::ModelReply{"observed denial",{}};return a::ModelReply{{},{{"write","Write",{}}}};};
            auto agents=h.start();const auto result=agents->run(h.context(h.parent()),{{"prompt","attempt write"}});CTEST_CHECK(!result.isError);CTEST_COMPARE(writes,0);CTEST_COMPARE(asks,0);
        }
    }
    void childSearchCatalogCannotExposeOrActivateDeniedTools() {
        Host h;h.engineOptions.taskToolsEnabled=true;int invoked=0;
        a::Tool tool;tool.definition={"mcp.fixture.read","Read delegated artifact",{{"type","object"}}, {},true,true,false,true};
        tool.execute=[&](const auto&,const auto&){++invoked;return a::ToolResult{"SCOPED_MCP"};};h.registry->add(tool);
        a::SubagentDefinition profile;profile.name="reader";profile.description="reader";profile.tools={"ToolSearch","mcp.fixture.read"};h.options.definitions={profile};
        h.model->next=[](const auto& r,const auto&){
            for(const auto& t:r.tools) if(t.name.starts_with("Task"))throw std::runtime_error("generated native task escaped scope");
            if(r.messages.back().role!=a::MessageRole::Tool)return a::ModelReply{{},{{"search","ToolSearch",{{"query","select:mcp.fixture.read,TaskCreate"}}}}};
            const auto& observation=r.messages.back();
            if(observation.toolCallId=="search") {
                for(const auto& t:observation.data["tools"].array()) if(t.object()["name"]!="mcp.fixture.read")throw std::runtime_error("scope leaked through search catalog");
                return a::ModelReply{{},{{"invoke","mcp.fixture.read",{}}}};
            }
            return a::ModelReply{observation.text,{}};
        };
        auto agents=h.start();auto result=agents->run(h.context(h.parent()),{{"prompt","find delegated tool"},{"subagent_type","reader"}});
        CTEST_CHECK(!result.isError);CTEST_COMPARE(invoked,1);CTEST_COMPARE(result.data["result"].object()["text"],"SCOPED_MCP");
    }
    void deadlineAndAbruptHostRecordRecovery() {
        Host h;h.options.maxRuntimeMs=40;
        h.model->next=[](const auto&,const auto& token)->a::ModelReply{while(true){token.throwIfCancelled();std::this_thread::sleep_for(2ms);}};
        const auto p=h.parent();std::string id;
        {
            auto agents=h.start();const auto result=agents->run(h.context(p),{{"prompt","wait"}});
            CTEST_CHECK(result.isError);CTEST_COMPARE(result.data["status"],"failed");CTEST_COMPARE(result.data["result"].object()["error_code"],"timeout");
            id=result.data["agentId"].text();
        }
        // The ownership lock is released. Simulate the durable record left by
        // a killed host; reopening must mark uncertainty and never rerun it.
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(h.options.stateDirectory).join(id+".json"));CTEST_CHECK(agent_files::openRead(file,filePathForIO));
        auto state=ii::json::read_document(agent_files::read(file,file.size())).value_or(ii::json::Item{}).object();file.close();state["status"]="running";state.erase("result");
        CTEST_CHECK(agent_files::openWrite(file,filePathForIO));agent_files::write(file,ii::json::serialize(state));file.close();
        std::atomic_int calls=0;h.model->next=[&](const auto&,const auto&){++calls;return a::ModelReply{"unexpected",{}};};
        auto recovered=h.start();CTEST_COMPARE(recovered->output(p.id,id)["status"],"interrupted");CTEST_COMPARE(calls.load(),0);
    }
    void resumedProfileCannotWidenItsOriginalTools() {
        Host h;int writes=0;
        h.registry->add({{"Write","write",{{"type","object"}}},[&](const auto&,const auto&){++writes;return a::ToolResult{"bad"};}});
        a::SubagentDefinition profile;profile.name="worker";profile.description="worker";profile.tools={"Read"};h.options.definitions={profile};
        const auto p=h.parent();std::string id;h.model->next=[](const auto&,const auto&){return a::ModelReply{"initial",{}};};
        {auto agents=h.start();id=agents->run(h.context(p),{{"prompt","initial"},{"subagent_type","worker"}}).data["agentId"].text();}
        h.options.definitions[0].tools={"Write"};
        h.model->next=[](const auto& r,const auto&){
            if(!r.tools.empty())throw std::runtime_error("resume widened tools");
            if(r.messages.back().role==a::MessageRole::Tool)return a::ModelReply{"denied",{}};
            return a::ModelReply{{},{{"write","Write",{}}}};
        };
        auto agents=h.start();auto result=agents->run(h.context(p),{{"resume",id},{"prompt","attempt write"}});
        CTEST_CHECK(!result.isError);CTEST_COMPARE(writes,0);
    }
    void childBackgroundShellsReachTerminalState() {
#if (!(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)) || TARGET_OS_IPHONE || defined(__ANDROID__)
        agent_ctest::skip("Background shell execution requires a desktop host");
#endif
        Host h;auto shells=std::make_shared<a::ShellTasks>(h.workspace,h.root.join("shells"));
        a::registerWorkspaceTools(*h.registry,h.workspace,shells);
        h.model->next=[](const auto& r,const auto&){
            if(r.messages.back().role==a::MessageRole::Tool)return a::ModelReply{"done",{}};
            return a::ModelReply{{},{{"shell","Bash",{{"command","sleep 30"},{"run_in_background",true}}}}};
        };
        const auto p=h.parent();auto agents=h.start();auto result=agents->run(h.context(p),{{"prompt","start background work"}});
        CTEST_CHECK(!result.isError);const auto tasks=shells->list(result.data["session_id"].text());CTEST_COMPARE(tasks.size(),1);
        const auto task=tasks.at(0).object();CTEST_CHECK(task["status"]!="pending" && task["status"]!="running");
        CTEST_CHECK(shells->list(p.id).empty());
    }
    void childStorageRejectsSymlinksAndInvalidRequestsLeaveNoRecord() {
        Host h;iiFileProvider::fsio::ensureDirectory(h.options.stateDirectory);
        CTEST_CHECK(createNativeTestLink(h.workspace,iiFileProvider::fsio::PathInfo(h.options.stateDirectory).join("sessions")));
        CTEST_THROWS(Error,h.start());
        CTEST_CHECK(removeNativeTestLink(iiFileProvider::fsio::PathInfo(h.options.stateDirectory).join("sessions")));
        auto agents=h.start();const auto p=h.parent();auto c=h.context(p);
        CTEST_THROWS(Error,agents->run(c,{{"prompt","do work"},{"unknown",true}}));
        CTEST_THROWS(Error,agents->run(c,{{"prompt","do work"},{"model","forbidden"}}));
        CTEST_THROWS(Error,agents->run(c,{{"prompt","do work"},{"max_turns",0}}));
        CTEST_THROWS(Error,agents->run(c,{{"prompt","do work"},{"max_turns",h.options.maxTurns+1}}));
        CTEST_CHECK(agents->list(p.id).empty());
        CTEST_CHECK(a::SessionStore(iiFileProvider::fsio::PathInfo(h.options.stateDirectory).join("sessions")).list().empty());
    }
    void expandedForkRequestIsValidatedBeforeSavingChild() {
        Host h;h.engineOptions.maxInputCharacters=64;
        auto agents=h.start();const auto p=h.parent();
        CTEST_THROWS(Error,agents->run(h.context(p),{{"prompt","short"},{"fork_context",true}}));
        CTEST_CHECK(agents->list(p.id).empty());
        CTEST_CHECK(a::SessionStore(iiFileProvider::fsio::PathInfo(h.options.stateDirectory).join("sessions")).list().empty());
    }
    void failedResumeCommitPreservesPreviousOutcome() {
        Host h;h.model->next=[](const auto&,const auto&){return a::ModelReply{"first outcome",{}};};
        auto agents=h.start();const auto p=h.parent();const auto c=h.context(p);
        const auto first=agents->run(c,{{"prompt","first"}});CTEST_CHECK(!first.isError);
        const auto id=first.data["agentId"].text();const auto before=agents->output(p.id,id);
        const auto path=iiFileProvider::fsio::PathInfo(h.options.stateDirectory).join(id+".json"),backup=path+".saved";
        CTEST_CHECK(agent_ctest::rename(path,backup));CTEST_CHECK(createNativeTestLink(backup,path));
        CTEST_THROWS(Error,agents->run(c,{{"prompt","resume"},{"resume",id}}));
        CTEST_COMPARE(agents->output(p.id,id),before);
        CTEST_CHECK(agent_ctest::remove(path));CTEST_CHECK(agent_ctest::rename(backup,path));
        CTEST_COMPARE(a::SessionStore(iiFileProvider::fsio::PathInfo(h.options.stateDirectory).join("sessions")).list().size(),1);
    }
    void shellCompletingBetweenListAndStopDoesNotFailChild() {
        Host h;int lists=0;bool modelFinished=false;
        a::Tool list;list.definition.name="ShellTaskList";list.definition.readOnly=true;list.definition.metadata={{"source","builtin.shell.control"}};
        list.execute=[&](const auto&,const auto&){
            if(!modelFinished)return a::ToolResult{{},{{"tasks",ii::json::Array{}}}};
            return a::ToolResult{{},{{"tasks",ii::json::Array{ii::json::Object{{"task_id","finished-shell"},{"status",++lists==1?"running":"completed"}}}}}};
        };
        a::Tool stop;stop.definition.name="TaskStop";stop.definition.metadata={{"source","builtin.shell.control"}};
        stop.execute=[](const auto&,const auto&)->a::ToolResult{throw Error(ErrorCode::InvalidArgument,"Shell task is not running");};
        h.registry->add(list);h.registry->add(stop);
        h.model->next=[&](const auto&,const auto&){modelFinished=true;return a::ModelReply{"done",{}};};
        auto agents=h.start();const auto result=agents->run(h.context(h.parent()),{{"prompt","finish"}});
        CTEST_CHECK(!result.isError);CTEST_COMPARE(result.data["status"],"completed");CTEST_COMPARE(lists,2);
    }
    void modelDelegationTraversesParentAndChildEngines() {
        Host h;h.registry->add({{"Read","read",{{"type","object"}}, {}, true},[](const auto&,const auto&){return a::ToolResult{"CHILD_OBSERVATION"};}});
        auto agents=h.start();auto eo=h.engineOptions;eo.additionalTools=a::Subagents::tools(agents);
        a::Engine engine(h.model,h.registry,h.policy,eo);auto parent=engine.createSession("local",h.workspace);
        h.model->next=[parent](const auto& r,const auto&){
            if(r.contextId==parent.id) {
                if(r.messages.back().role==a::MessageRole::Tool) return a::ModelReply{r.messages.back().data["result"].object()["text"].text(),{}};
                return a::ModelReply{{},{{"delegate","Agent",{{"prompt","read file"}}}}};
            }
            for(const auto& t:r.tools) if(t.name=="Agent")throw std::runtime_error("recursive Agent exposed");
            if(r.messages.back().role==a::MessageRole::Tool)return a::ModelReply{r.messages.back().text,{}};
            return a::ModelReply{{},{{"read","Read",{}}}};
        };
        const auto result=engine.run({parent.id,"delegate"}).result.get();
        CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_COMPARE(result.text,"CHILD_OBSERVATION");
        const auto saved=engine.session(parent.id);CTEST_COMPARE(saved.messages.size(),4);CTEST_CHECK(a::pendingToolCalls(saved.messages).empty());
        CTEST_COMPARE(agents->list(parent.id).size(),1);
    }
    void foregroundScopeAndResume() {
        Host h; int writes=0;
        h.registry->add({{"Read", "read", {{"type","object"}}, {}, true}, [](const auto&,const auto&){return a::ToolResult{"observed"};}});
        h.registry->add({{"Write", "write", {{"type","object"}}}, [&](const auto&,const auto&){++writes;return a::ToolResult{"wrote"};}});
        a::SubagentDefinition profile; profile.name="reader"; profile.description="Read only"; profile.systemPrompt="specialist"; profile.tools={"Read"};
        h.options.definitions={profile}; auto parent=h.parent(); auto c=h.context(parent);
        h.model->next=[](const auto& r,const auto&){
            for(const auto& tool:r.tools) if(tool.name!="Read") throw std::runtime_error("leaked child tool");
            if(r.systemPrompt!="specialist") throw std::runtime_error("profile prompt missing");
            if(r.messages.back().role==a::MessageRole::Tool) return a::ModelReply{r.messages.back().text,{}};
            return a::ModelReply{{},{{"read-id","Read",{}}}};
        };
        std::string id;
        {
            auto agents=h.start(); auto result=agents->run(c,{{"prompt","read"},{"description","inspect"},{"subagent_type","reader"}});
            CTEST_CHECK(!result.isError); CTEST_COMPARE(result.data["status"],"completed"); CTEST_COMPARE(result.data["result"].object()["text"],"observed");
            id=result.data["agentId"].text(); CTEST_CHECK(!id.empty()); CTEST_COMPARE(writes,0);
            CTEST_CHECK(a::SessionStore(h.engineOptions.sessionsDirectory).load(parent.id).messages.empty());
        }
        auto resumed=h.start(); h.model->next=[](const auto& r,const auto&){
            if(r.messages.size()<4) throw std::runtime_error("child history lost");
            return a::ModelReply{"resumed",{}};
        };
        auto result=resumed->run(c,{{"prompt","continue"},{"resume",id}});
        CTEST_CHECK(!result.isError); CTEST_COMPARE(result.data["agentId"],id); CTEST_COMPARE(result.data["result"].object()["text"],"resumed");
        CTEST_THROWS(Error,resumed->output(h.parent().id,id));
    }
    void deniedToolAndCancelledForeground() {
        Host h; std::atomic_int writes=0;
        h.registry->add({{"Write","write",{{"type","object"}}},[&](const auto&,const auto&){++writes;return a::ToolResult{"bad"};}});
        a::SubagentDefinition profile; profile.name="reader"; profile.description="reader"; profile.tools={"Read"}; h.options.definitions={profile};
        h.model->next=[](const auto& r,const auto&){ if(r.messages.back().role==a::MessageRole::Tool) return a::ModelReply{"denial observed",{}};return a::ModelReply{{},{{"write-id","Write",{}}}};};
        auto agents=h.start(); auto c=h.context(h.parent());
        auto result=agents->run(c,{{"prompt","attempt"},{"subagent_type","reader"}}); CTEST_CHECK(!result.isError); CTEST_COMPARE(writes.load(),0);
        h.model->next=[](const auto&,const auto& token)->a::ModelReply{while(true){token.throwIfCancelled();std::this_thread::sleep_for(2ms);}};
        auto pending=std::async(std::launch::async,[&]{return agents->run(c,{{"prompt","wait"},{"subagent_type","reader"}});});
        agent_ctest::processFor(20); c.cancellation.cancel(); CTEST_CHECK(pending.wait_for(2s)==std::future_status::ready);
        CTEST_COMPARE(pending.get().data["status"],"cancelled");
    }
    void backgroundCapacityStopNotificationAndRestart() {
        Host h; h.options.maxConcurrent=1;
        h.model->next=[](const auto&,const auto& token)->a::ModelReply{while(true){token.throwIfCancelled();std::this_thread::sleep_for(2ms);}};
        auto p=h.parent(); auto c=h.context(p); std::string id;
        {
            auto agents=h.start(); auto result=agents->run(c,{{"prompt","wait"},{"run_in_background",true}});
            CTEST_CHECK(!result.isError); CTEST_COMPARE(result.data["status"],"async_launched"); id=result.data["agentId"].text();
            c.cancellation.cancel(); auto state=agents->output(p.id,id,false); CTEST_CHECK(state["status"]=="running" || state["status"]=="queued");
            auto fresh=h.context(p); CTEST_THROWS(Error,agents->run(fresh,{{"prompt","overflow"},{"run_in_background",true}}));
            agents->stop(p.id,id); CTEST_COMPARE(agents->output(p.id,id,true,2000)["status"],"cancelled");
            const auto queued=a::InputQueue(iiFileProvider::fsio::PathInfo(h.engineOptions.sessionsDirectory).join("inputs")).snapshot(p.id);
            CTEST_COMPARE(queued["inputs"].array().size(),1); CTEST_CHECK(queued["inputs"].array()[0].object()["text"].text().contains(id));
        }
        auto again=h.start(); CTEST_COMPARE(again->output(p.id,id)["status"],"cancelled");
    }
    void forkContextUsesIndependentPairedSnapshot() {
        Host h; auto p=h.parent();
        p.messages={ {"user",a::MessageRole::User,"parent evidence"}, {"assistant",a::MessageRole::Assistant,{},{{"pending","Agent",{}}}} };
        h.model->next=[](const auto& r,const auto&){
            if(!a::pendingToolCalls(r.messages).empty()) throw std::runtime_error("unpaired parent calls");
            if(r.messages.front().text!="parent evidence" || r.systemPrompt!="parent system") throw std::runtime_error("fork missing context");
            return a::ModelReply{"forked",{}};
        };
        auto agents=h.start(); auto result=agents->run(h.context(p),{{"prompt","use parent"},{"fork_context",true}});
        CTEST_CHECK(!result.isError); CTEST_COMPARE(p.messages.size(),2); CTEST_COMPARE(a::pendingToolCalls(p.messages).size(),1);
    }
    void forkContextCopiesReferencedArtifactsIntoChildOwnership() {
        Host h;auto p=h.parent();const auto artifacts=iiFileProvider::fsio::PathInfo(h.engineOptions.sessionsDirectory).join(p.id+"/artifacts");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(artifacts));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(artifacts+"/result");CTEST_CHECK(agent_files::openWrite(file,filePathForIO));agent_files::write(file,"parent evidence bytes");file.close();
        p.messages={{"u",a::MessageRole::User,artifacts+"/result"}};auto context=h.context(p);context.artifactsDirectory=artifacts;
        std::string copied;h.model->next=[&](const auto& request,const auto&){copied=request.messages.front().text;iiFileProvider::native::Device backup(false); const auto backupPathForIO=iiFileProvider::fsio::path(copied);
            if(copied==artifacts+"/result"||!agent_files::openRead(backup,backupPathForIO)||agent_files::read(backup,backup.size())!="parent evidence bytes")throw std::runtime_error("missing child artifact");
            return a::ModelReply{"copied",{}};};
        auto agents=h.start();const auto result=agents->run(context,{{"prompt","inspect evidence"},{"fork_context",true}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
        CTEST_CHECK(copied.contains('/'+result.data["session_id"].text()+"/artifacts/"));CTEST_CHECK(agent_ctest::remove(artifacts+"/result"));CTEST_CHECK(agent_ctest::exists(copied));
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    SubagentTests tests;
    runner.run("runtimePermissionsAreInheritedAtAdmissionAndRefreshedOnResume", [&] { tests.runtimePermissionsAreInheritedAtAdmissionAndRefreshedOnResume(); });
    runner.run("allPendingCompletionsOfAResumedBackgroundChildAreTransferred", [&] { tests.allPendingCompletionsOfAResumedBackgroundChildAreTransferred(); });
    runner.run("interruptedNotificationTransferCanBeRetriedAndRecoveredAfterReopen", [&] { tests.interruptedNotificationTransferCanBeRetriedAndRecoveredAfterReopen(); });
    runner.run("deliveryPreparationCanInspectChildrenWhileTransferWaits", [&] { tests.deliveryPreparationCanInspectChildrenWhileTransferWaits(); });
    runner.run("backgroundChildrenAndPendingNotificationsFollowTheirNewOwner", [&] { tests.backgroundChildrenAndPendingNotificationsFollowTheirNewOwner(); });
    runner.run("childrenUseLiveAdditionalDirectoriesWithoutWideningToolScope", [&] { tests.childrenUseLiveAdditionalDirectoriesWithoutWideningToolScope(); });
    runner.run("subagentHooksAreScopedAndCanRequireAnotherTurn", [&] { tests.subagentHooksAreScopedAndCanRequireAnotherTurn(); });
    runner.run("startHookVetoHasARecordedFailureAndNoModelExecution", [&] { tests.startHookVetoHasARecordedFailureAndNoModelExecution(); });
    runner.run("profilePermissionModeCannotGrantParentDeniedActions", [&] { tests.profilePermissionModeCannotGrantParentDeniedActions(); });
    runner.run("childSearchCatalogCannotExposeOrActivateDeniedTools", [&] { tests.childSearchCatalogCannotExposeOrActivateDeniedTools(); });
    runner.run("deadlineAndAbruptHostRecordRecovery", [&] { tests.deadlineAndAbruptHostRecordRecovery(); });
    runner.run("resumedProfileCannotWidenItsOriginalTools", [&] { tests.resumedProfileCannotWidenItsOriginalTools(); });
    runner.run("childBackgroundShellsReachTerminalState", [&] { tests.childBackgroundShellsReachTerminalState(); });
    runner.run("childStorageRejectsSymlinksAndInvalidRequestsLeaveNoRecord", [&] { tests.childStorageRejectsSymlinksAndInvalidRequestsLeaveNoRecord(); });
    runner.run("expandedForkRequestIsValidatedBeforeSavingChild", [&] { tests.expandedForkRequestIsValidatedBeforeSavingChild(); });
    runner.run("failedResumeCommitPreservesPreviousOutcome", [&] { tests.failedResumeCommitPreservesPreviousOutcome(); });
    runner.run("shellCompletingBetweenListAndStopDoesNotFailChild", [&] { tests.shellCompletingBetweenListAndStopDoesNotFailChild(); });
    runner.run("modelDelegationTraversesParentAndChildEngines", [&] { tests.modelDelegationTraversesParentAndChildEngines(); });
    runner.run("foregroundScopeAndResume", [&] { tests.foregroundScopeAndResume(); });
    runner.run("deniedToolAndCancelledForeground", [&] { tests.deniedToolAndCancelledForeground(); });
    runner.run("backgroundCapacityStopNotificationAndRestart", [&] { tests.backgroundCapacityStopNotificationAndRestart(); });
    runner.run("forkContextUsesIndependentPairedSnapshot", [&] { tests.forkContextUsesIndependentPairedSnapshot(); });
    runner.run("forkContextCopiesReferencedArtifactsIntoChildOwnership", [&] { tests.forkContextCopiesReferencedArtifactsIntoChildOwnership(); });
    return runner.result();
}
