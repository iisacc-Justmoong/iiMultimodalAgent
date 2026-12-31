#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <chrono>
#include <memory>
#include <AgentFiles.h>
#include "iiMultimodalAgent/agent/Engine.h"
#include "iiMultimodalAgent/agent/Api.h"
#include "iiMultimodalAgent/agent/ShellTasks.h"
#include "iiMultimodalAgent/agent/Subagents.h"
#include "EventWait.h"
#include <atomic>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
class Model final:public a::Model {
public:
    std::atomic_bool foreground=false,child=false,releaseChild=false;
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken& token,const TextCallback&) override {
        const auto prompt=request.messages.back().text;
        if(prompt=="foreground") {foreground=true;while(!token.isCancelled())std::this_thread::sleep_for(1ms);token.throwIfCancelled();}
        if(prompt=="child") {child=true;while(!releaseChild&&!token.isCancelled())std::this_thread::sleep_for(1ms);token.throwIfCancelled();}
        if(prompt=="fresh")for(const auto& message:request.messages)if(message.text.contains("OLD_SECRET"))throw std::runtime_error("Old context leaked after clear");
        return {"ANSWER"};
    }
};
struct Host {
    agent_ctest::Workspace root;std::string workspace=root.join("work");
    std::shared_ptr<Model> model=std::make_shared<Model>();
    std::shared_ptr<a::ToolRegistry> registry=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::RulePolicy> policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    a::EngineOptions options{.decision={.enabled=false}};
    Host(){iiFileProvider::fsio::ensureDirectory(workspace);options.sessionsDirectory=root.join("sessions");options.compaction.automatic=false;options.taskToolsEnabled=true;}
};
}
class SessionClearTests final {
public:
    void failuresReturnTheNewIdentityAndCloseWaitsForAnAdmittedClear() {
        Host h;std::atomic_bool entering=false,release=false;bool failStart=true;
        h.options.hooks.push_back([&](const a::HookInput& input,const CancellationToken&) {
            if(input.kind==a::HookKind::SessionStart&&input.context["source"]=="clear"&&failStart)throw std::runtime_error("EXPECTED_START_FAILURE");
            return a::HookResult{};
        });
        a::Engine engine(h.model,h.registry,h.policy,h.options);const auto old=engine.createSession("fixture",h.workspace).id;
        CancellationToken cancelled;cancelled.cancel();CTEST_THROWS(Error,engine.clearSession(old,cancelled));CTEST_COMPARE(engine.sessions().size(),1);
        const auto failed=engine.clearSession(old);CTEST_CHECK(!failed["complete"].flag());const auto next=failed["session_id"].text();CTEST_CHECK(!next.empty());
        CTEST_CHECK(ii::json::serialize(failed).contains("EXPECTED_START_FAILURE"));failStart=false;
        CTEST_COMPARE(engine.run({next,"recover"}).result.get().status,a::RunStatus::Completed);
        a::Tool barrier;barrier.definition={"owner","Trusted transfer",{{"type","object"}}};barrier.execute=[](const auto&,const auto&){return a::ToolResult{};};
        barrier.transferSession=[&](const auto&,const auto&,const auto&){entering=true;const auto until=std::chrono::steady_clock::now()+2s;
            while(!release&&std::chrono::steady_clock::now()<until)std::this_thread::sleep_for(1ms);return ii::json::Array{};};h.registry->add(barrier);
        auto clear=std::async(std::launch::async,[&]{return engine.clearSession(next);});CTEST_WAIT_DEFAULT(entering.load());
        auto close=std::async(std::launch::async,[&]{return engine.close();});CTEST_COMPARE(close.wait_for(30ms),std::future_status::timeout);
        release=true;const auto completed=clear.get();CTEST_CHECK(completed["complete"].flag());CTEST_CHECK(!close.get().empty());
        CTEST_COMPARE(engine.run({completed["session_id"].text(),"closed"}).result.get().errorCode,ErrorCode::ShuttingDown);
    }
    void clearStartsANewConversationImmediatelyAndRetainsOldHistory() {
        Host h;std::vector<std::string> lifecycle;h.options.hooks.push_back([&](const a::HookInput& input,const CancellationToken&) {
            a::HookResult result;
            if(input.kind==a::HookKind::SessionStart) {
                const auto source=input.context["source"].text();lifecycle.push_back("start:"+source);
                if(source=="clear"){result.feedback="CLEAR_CONTEXT";result.initialUserMessage="INITIAL_AFTER_CLEAR";}
            }
            if(input.kind==a::HookKind::SessionEnd)lifecycle.push_back("end:"+input.context["reason"].text());
            return result;
        });
        a::Engine engine(h.model,h.registry,h.policy,h.options);
        const auto old=engine.createSession("fixture",h.workspace,"HOST_SYSTEM").id;
        CTEST_COMPARE(engine.run({old,"OLD_SECRET"}).result.get().status,a::RunStatus::Completed);
        engine.enqueueInput(old,{{"text","OLD_PENDING"}});
        engine.runTaskTool(old,"TaskCreate",{{"subject","old task"},{"description","retained only in old session"}});
        const auto report=engine.clearSession(old);const auto next=report["session_id"].text();
        CTEST_CHECK_MESSAGE(report["complete"].flag(),(std::string(ii::json::serialize(report))).c_str());CTEST_CHECK(next!=old&&!next.empty());
        CTEST_COMPARE(report["previous_session_id"],old);CTEST_COMPARE(lifecycle,(std::vector<std::string>{"start:startup","end:clear","start:clear"}));
        const auto session=engine.session(next);CTEST_COMPARE(session.parentSessionId,old);CTEST_COMPARE(session.systemPrompt,"HOST_SYSTEM");
        CTEST_COMPARE(session.messages.size(),1);CTEST_COMPARE(session.messages.front().text,"CLEAR_CONTEXT");CTEST_CHECK(session.compactions.empty());
        CTEST_COMPARE(engine.session(old).messages.size(),2);CTEST_COMPARE(engine.queuedInputs(old)["count"],1);
        CTEST_COMPARE(engine.queuedInputs(next)["inputs"].array().front().object()["text"],"INITIAL_AFTER_CLEAR");
        CTEST_CHECK(engine.runTaskTool(next,"TaskList").data["tasks"].array().empty());
        CTEST_COMPARE(engine.run({next,"fresh"}).result.get().status,a::RunStatus::Completed);CTEST_COMPARE(lifecycle.size(),3);
        CTEST_COMPARE(a::SessionStore(h.options.sessionsDirectory).metadata(next).parentSessionId,old);
        engine.close();CTEST_COMPARE(lifecycle.back(),"end:other");
    }
    void clearCancelsForegroundButKeepsBackgroundChildrenAndShells() {
#if !defined(__APPLE__) && !defined(__linux__)
        agent_ctest::skip("Requires a desktop POSIX shell");
#endif
        Host h;auto shells=std::make_shared<a::ShellTasks>(h.workspace,h.root.join("shells"));a::registerShellTaskControls(*h.registry,shells);
        a::registerWorkspaceTools(*h.registry,h.workspace);
        a::SubagentOptions children;children.workingDirectory=h.workspace;children.stateDirectory=h.root.join("children");
        auto agents=std::make_shared<a::Subagents>(h.model,h.registry,h.policy,h.options,children);a::Subagents::attach(h.options,agents);
        a::Engine engine(h.model,h.registry,h.policy,h.options);const auto old=engine.createSession("fixture",h.workspace).id;
        const auto child=engine.runSubagentTool(old,"Agent",{{"prompt","child"},{"run_in_background",true}}).data["agentId"].text();
        CTEST_WAIT_DEFAULT(h.model->child.load());
        const auto shellId=shells->start({old,{},h.workspace},"while [ ! -f release ]; do sleep .02; done; printf SHELL_FINISHED")["task_id"].text();
        auto run=engine.run({old,"foreground"});CTEST_WAIT_DEFAULT(h.model->foreground.load());
        const auto report=engine.clearSession(old);CTEST_CHECK(report["complete"].flag());const auto next=report["session_id"].text();
        CTEST_COMPARE(run.result.get().status,a::RunStatus::Cancelled);CTEST_COMPARE(agents->list(next).size(),1);CTEST_CHECK(agents->list(old).empty());
        CTEST_THROWS(Error,agents->output(old,child));CTEST_THROWS(Error,shells->output(old,shellId));
        h.model->releaseChild=true;CTEST_COMPARE(agents->output(next,child,true)["status"],"completed");
        iiFileProvider::native::Device release(false); const auto releasePathForIO=iiFileProvider::fsio::path(h.workspace+"/release");CTEST_CHECK(agent_files::openWrite(release,releasePathForIO));release.close();
        CTEST_COMPARE(shells->output(next,shellId,true,3000)["task"].object()["output"],"SHELL_FINISHED");
        CTEST_COMPARE(engine.queuedInputs(next)["count"],1);CTEST_COMPARE(engine.queuedInputs(old)["count"],0);engine.close();agents->close();
    }
    void apiClearIsScopedAndChecksSessionCapacityBeforeEnding() {
        Host h;a::ApiOptions options{.engine={.decision={.enabled=false}}};options.workingDirectory=h.workspace;options.stateDirectory=h.root.join("private");options.maxSessionsPerClient=2;
        const std::string token(48,'a'),other(48,'b');options.clientTokens={{"client",token},{"other",other}};
        a::Api api(h.model,h.registry,h.policy,options);
        auto call=[&](const std::string& method,const ii::json::Object& params){return api.dispatch(method,params,token).result.get().object();};
        const auto id=call("agent.sessions.create",{{"model","fixture"}}).field("session_id");
        CTEST_THROWS(Error,api.dispatch("agent.sessions.clear",{{"session_id",id}},other).result.get());
        const auto clear=call("agent.sessions.clear",{{"session_id",id}});CTEST_CHECK(clear["complete"].flag());CTEST_CHECK(clear["session_id"]!=id);
        CTEST_COMPARE(call("agent.sessions.get",{{"session_id",clear["session_id"]}})["parent_session_id"],id);
        CTEST_THROWS(Error,call("agent.sessions.clear",{{"session_id",clear["session_id"]}}));
        CTEST_COMPARE(call("agent.run",{{"session_id",clear["session_id"]},{"prompt","still active"}})["status"],"completed");
    }
};
int main(int argc, char** argv)
{
    
    if (argc > 2) {
        std::cerr << "Expected a case name or --offline" << std::endl;
        return 1;
    }
    const std::string_view selection = argc == 2 ? argv[1] : "";
    const bool offline = selection == "--offline";
    agent_ctest::CTestRunner runner(offline ? std::string_view{} : selection);
    SessionClearTests tests;
    runner.run("failuresReturnTheNewIdentityAndCloseWaitsForAnAdmittedClear", [&] { tests.failuresReturnTheNewIdentityAndCloseWaitsForAnAdmittedClear(); });
    runner.run("clearStartsANewConversationImmediatelyAndRetainsOldHistory", [&] { tests.clearStartsANewConversationImmediatelyAndRetainsOldHistory(); });
    if (!offline)
        runner.run("clearCancelsForegroundButKeepsBackgroundChildrenAndShells", [&] { tests.clearCancelsForegroundButKeepsBackgroundChildrenAndShells(); });
    runner.run("apiClearIsScopedAndChecksSessionCapacityBeforeEnding", [&] { tests.apiClearIsScopedAndChecksSessionCapacityBeforeEnding(); });
    return runner.result();
}
