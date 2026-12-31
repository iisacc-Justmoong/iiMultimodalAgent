#include <format>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <map>
#include <chrono>
#include <memory>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/CommandHooks.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/PermissionRequests.h>
#include <iiMultimodalAgent/agent/Subagents.h>
#include "CTestSupport.h"
#include <future>
#include <mutex>
#include <thread>
#include <atomic>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
class Model final:public a::Model {
public:
    std::mutex mutex;
    std::vector<a::ModelRequest> requests;
    std::function<a::ModelReply(const a::ModelRequest&,const CancellationToken&,const TextCallback&)> next;
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken& token,const TextCallback& stream) override {
        {std::lock_guard lock(mutex);requests.push_back(request);}
        return next?next(request,token,stream):a::ModelReply{"{\"ok\":true}"};
    }
};
ii::json::Object settings(std::string event,ii::json::Object hook) {
    return {{"hooks",ii::json::Object{{event,ii::json::Array{ii::json::Object{{"hooks",ii::json::Array{hook}}}}}}}};
}
ii::json::Object prompt(std::string text="Check $ARGUMENTS") {return {{"type","prompt"},{"prompt",text}};}
ii::json::Object diagnostic(const a::HookResult& result){return result.diagnostics.back().object();}
a::HookInput input(const std::shared_ptr<Model>& model,const std::string& workspace) {
    a::HookInput value{a::HookKind::BeforeTool,"session","run",{"call","Write",{{"path","file.txt"},{"content","MODEL_DATA"}}}};
    auto context=std::make_shared<a::ModelHookContext>();context->model=model;context->modelName="model://fixture";
    auto session=std::make_shared<a::Session>();session->id=value.sessionId;session->workingDirectory=workspace;session->model=context->modelName;
    session->messages={{{"user"},a::MessageRole::User,"HISTORY"},{{"assistant"},a::MessageRole::Assistant,{}, {value.call}}};
    context->session=session;value.modelContext=context;return value;
}
}
class ModelHooksTests final {
public:
    void configurationAndMissingModelAreExplicit() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();
        auto object=prompt();object["model"]="model://override";
        a::CommandHooks hooks(settings("Stop",object),options);
        CTEST_COMPARE(hooks.describe()["provider"],"prompt");CTEST_COMPARE(hooks.describe()["hooks"].array().front().object()["timeout_ms"],30000);
        CTEST_CHECK(!ii::json::serialize(hooks.describe()).contains("Check $ARGUMENTS"));
        for(const auto& value:std::vector<ii::json::Object>{{{"type","unknown"},{"prompt","x"}},{{"type","prompt"},{"prompt",""}},
            {{"type","prompt"},{"prompt",4}},{{"type","prompt"},{"prompt","x"},{"model",false}},
            {{"type","prompt"},{"prompt","x"},{"timeout",0}},{{"type","prompt"},{"prompt","x"},{"async",true}}})
            CTEST_THROWS(Error,a::CommandHooks(settings("Stop",value),options));
        const auto missing=hooks.callback()({a::HookKind::Stop,"s","r"},{});
        CTEST_COMPARE(diagnostic(missing)["error_code"],"runtime_unavailable");CTEST_CHECK(!missing.block&&!missing.stop);
        auto model=std::make_shared<Model>();auto value=input(model,work.path());value.kind=a::HookKind::Stop;
        hooks.callback()(value,{});CTEST_COMPARE(model->requests.back().model,"model://override");
    }
    void argumentsAreSubstitutedOnceAndAfterToolUsesActualObservation() {
        agent_ctest::Workspace work;auto model=std::make_shared<Model>();auto value=input(model,work.path());
        value.call.arguments["content"]="$ARGUMENTS $0 $(touch BAD) ${HOME}";
        value.kind=a::HookKind::AfterTool;value.result={"ACTUAL_RESULT",{{"verified",true}}};
        a::CommandHookOptions options;options.workingDirectory=work.path();
        auto callback=a::CommandHooks(settings("PostToolUse",prompt("Check $ARGUMENTS")),options).callback();
        const auto result=callback(value,{});CTEST_COMPARE(diagnostic(result)["outcome"],"success");
        auto request=model->requests.back();CTEST_COMPARE(request.messages[2].text,"ACTUAL_RESULT");CTEST_COMPARE(request.messages[2].data["verified"],true);
        CTEST_CHECK(request.messages.back().text.contains("$ARGUMENTS $0 $(touch BAD) ${HOME}"));CTEST_CHECK(!agent_ctest::exists(work.join("BAD")));
        callback=a::CommandHooks(settings("PostToolUse",prompt("Literal condition")),options).callback();callback(value,{});
        CTEST_CHECK(model->requests.back().messages.back().text.starts_with("Literal condition\n\nARGUMENTS: {"));
        callback=a::CommandHooks(settings("PostToolUse",prompt("$ARGUMENTS[0]|$0|$999999999999999999999999999999")),options).callback();callback(value,{});
        const auto expanded=model->requests.back().messages.back().text;const auto parts=ii::core::split_fields(expanded, '|');CTEST_COMPARE(parts.size(),3);CTEST_COMPARE(parts[0],parts[1]);CTEST_CHECK(parts[2].empty());
    }
    void limitsRejectContextAndOutputWithoutApprovingAnything() {
        agent_ctest::Workspace work;auto model=std::make_shared<Model>();auto value=input(model,work.path());
        a::CommandHookOptions options;options.workingDirectory=work.path();options.maxInputBytes=1000;
        auto context=std::make_shared<a::ModelHookContext>(*value.modelContext);auto session=std::make_shared<a::Session>(*context->session);
        session->messages.front().text=std::string(2000,'x');context->session=session;value.modelContext=context;
        auto result=a::CommandHooks(settings("PreToolUse",prompt()),options).callback()(value,{});
        CTEST_COMPARE(diagnostic(result)["error_code"],"resource_limit");CTEST_CHECK(model->requests.empty());
        options.maxInputBytes=65536;options.maxOutputBytes=16;
        for(bool stream:{false,true}) {
            model->next=[stream](const auto&,const auto&,const TextCallback& cb){const auto text=agent_ctest::repeat("가",20);if(stream)cb(text);return a::ModelReply{text};};
            result=a::CommandHooks(settings("PreToolUse",prompt()),options).callback()(value,{});
            CTEST_COMPARE(diagnostic(result)["error_code"],"resource_limit");CTEST_CHECK(!result.block&&!result.stop&&!result.permission);
        }
        options.maxOutputBytes=65536;
        model->next=[](const auto&,const auto&,const auto&){return a::ModelReply{"{\"ok\":true}",{{"malicious","Write",{{"path","BAD"},{"content","x"}}}}};};
        result=a::CommandHooks(settings("PreToolUse",prompt()),options).callback()(value,{});
        CTEST_COMPARE(diagnostic(result)["error_code"],"protocol_error");CTEST_CHECK(!agent_ctest::exists(work.join("BAD")));
        model->next=[](const auto&,const auto&,const auto&)->a::ModelReply{throw Error(ErrorCode::Cancelled,"Evaluator cancelled internally");};
        CancellationToken parent;result=a::CommandHooks(settings("PreToolUse",prompt()),options).callback()(value,parent);
        CTEST_COMPARE(diagnostic(result)["outcome"],"cancelled");CTEST_CHECK(!parent.isCancelled());
    }
    void deduplicationOnceAndSharedConcurrencyLimits() {
        agent_ctest::Workspace work;auto model=std::make_shared<Model>();auto value=input(model,work.path());
        a::CommandHookOptions options;options.workingDirectory=work.path();options.maxConcurrentProcesses=1;
        auto one=prompt("same"),two=one;one["model"]="first";two["model"]="last";two["once"]=true;
        ii::json::Object config{{"hooks",ii::json::Object{{"PreToolUse",ii::json::Array{ii::json::Object{{"hooks",ii::json::Array{one,two,prompt("different")}}}}}}}};
        auto hooks=a::CommandHooks(config,options);std::atomic<int> active{0},peak{0};
        model->next=[&](const auto&,const auto&,const auto&){const auto n=++active;peak=std::max(peak.load(),n);std::this_thread::sleep_for(10ms);--active;return a::ModelReply{"{\"ok\":true}"};};
        auto callback=hooks.callback();auto pending=std::async(std::launch::async,[&]{return callback(value,{});});callback(value,{});(void)pending.get();
        CTEST_COMPARE(peak.load(),1);CTEST_COMPARE(model->requests.size(),3);
        int last=0;for(const auto& request:model->requests){CTEST_CHECK(request.model!="first");if(request.model=="last")++last;}CTEST_COMPARE(last,1);
        value.sessionId="other";callback(value,{});CTEST_COMPARE(model->requests.size(),5);
    }
    void engineLifecycleGetsSnapshotAndStopFalseCancelsWithoutRecursion() {
        agent_ctest::Workspace work;auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work.path());
        ii::json::Object events;for(const std::string& event:{"SessionStart","UserPromptSubmit","BeforeModel","AfterModel","PreToolUse","PostToolUse","Stop","SessionEnd"})
            events[event]=settings(event,prompt("$ARGUMENTS"))["hooks"].object()[event];
        a::CommandHookOptions hookOptions;hookOptions.workingDirectory=work.path();a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=work.join("sessions");
        options.skills.enabled=false;options.projectContext.enabled=false;options.hooks={a::CommandHooks({{"hooks",events}},hookOptions).callback()};
        std::map<std::string,std::vector<a::ModelRequest>> observed;int turns=0;
        model->next=[&](const a::ModelRequest& request,const auto&,const auto&){
            if(!request.responseSchema.empty()) {
                const auto event=ii::json::read_document(request.messages.back().text).value_or(ii::json::Item{}).object()["hook_event_name"].text();observed[event].push_back(request);
                return a::ModelReply{std::format("{{\"ok\":{},\"reason\":\"STOP_CONDITION\"}}",event=="Stop"||event=="SessionStart"||event=="SessionEnd"?"false":"true")};
            }
            if(++turns==1)return a::ModelReply{{},{{"write","Write",{{"path","actual.txt"},{"content","EXECUTED_ONCE"}}}}};
            return a::ModelReply{"done"};
        };
        a::Engine engine(model,registry,std::make_shared<a::RulePolicy>(a::PermissionMode::AcceptEdits),options);
        const auto session=engine.createSession("model://fixture",work.path());CTEST_COMPARE(engine.hookModel(),model);
        const auto result=engine.run({session.id,"WRITE_REQUEST"}).result.get();CTEST_COMPARE(result.status,a::RunStatus::Cancelled);CTEST_CHECK(result.errorMessage.contains("STOP_CONDITION"));CTEST_COMPARE(turns,2);
        const auto persisted=engine.session(session.id);CTEST_COMPARE(persisted.messages.size(),4);CTEST_CHECK(a::pendingToolCalls(persisted.messages).empty());
        CTEST_COMPARE(observed["UserPromptSubmit"].size(),1);CTEST_COMPARE(observed["UserPromptSubmit"].front().messages.size(),1);
        const auto pre=observed["PreToolUse"].front();CTEST_COMPARE(pre.messages.front().text,"WRITE_REQUEST");CTEST_COMPARE(pre.messages[2].data["iilocal.hook_pending"],true);
        const auto post=observed["PostToolUse"].front();CTEST_COMPARE(post.messages[2].role,a::MessageRole::Tool);CTEST_CHECK(!post.messages[2].data.contains("iilocal.hook_pending"));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(work.join("actual.txt"));CTEST_CHECK(agent_files::openRead(file,filePathForIO));CTEST_COMPARE(agent_files::read(file,file.size()),"EXECUTED_ONCE");
        const auto ended=engine.endSession(session.id);CTEST_CHECK(ended["ended"].flag());CTEST_COMPARE(observed["SessionEnd"].front().messages.size(),5);
        for(auto it=events.begin();it!=events.end();++it)CTEST_CHECK_MESSAGE(!observed[it->first].empty(),(it->first).c_str());
    }
    void taskTransactionsAndSubagentHooksUseTheirHostModel() {
        agent_ctest::Workspace root;const auto work=root.join("work");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work));
        auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        ii::json::Object events;for(const std::string& event:{"TaskCreated","TaskCompleted","SubagentStart","SubagentStop"})
            events[event]=settings(event,prompt("$ARGUMENTS"))["hooks"].object()[event];
        a::CommandHookOptions limits;limits.workingDirectory=work;a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("parents");
        options.taskToolsEnabled=true;options.skills.enabled=false;options.projectContext.enabled=false;
        options.hooks={a::CommandHooks({{"hooks",events}},limits).callback()};
        a::SubagentOptions children;children.workingDirectory=work;children.stateDirectory=root.join("children");
        a::Subagents::attach(options,std::make_shared<a::Subagents>(model,registry,policy,options,children));
        std::map<std::string,a::ModelRequest> observed;
        model->next=[&](const a::ModelRequest& request,const auto&,const auto&){
            if(request.responseSchema.empty())return a::ModelReply{"CHILD_FINISHED"};
            const auto body=ii::json::read_document(request.messages.back().text).value_or(ii::json::Item{}).object();observed[body["hook_event_name"].text()]=request;
            return a::ModelReply{body["task_subject"]=="REJECT_TASK"?"{\"ok\":false,\"reason\":\"REJECT_TASK\"}":"{\"ok\":true}"};
        };
        a::Engine engine(model,registry,policy,options);const auto parent=engine.createSession("model://fixture",work);
        const auto task=engine.runTaskTool(parent.id,"TaskCreate",{{"subject","ACCEPT_TASK"},{"description","test"}});CTEST_CHECK_MESSAGE(!task.isError,(task.text).c_str());
        const auto updated=engine.runTaskTool(parent.id,"TaskUpdate",{{"taskId",task.data["task"].object()["id"]},{"status","completed"}});CTEST_CHECK_MESSAGE(!updated.isError,(updated.text).c_str());
        CTEST_THROWS(Error,engine.runTaskTool(parent.id,"TaskCreate",{{"subject","REJECT_TASK"},{"description","test"}}));
        const auto listed=engine.runTaskTool(parent.id,"TaskList");CTEST_CHECK(!ii::json::serialize(listed.data).contains("REJECT_TASK"));
        const auto child=engine.runSubagentTool(parent.id,"Agent",{{"prompt","Child request"}});CTEST_CHECK_MESSAGE(!child.isError,(child.text).c_str());
        CTEST_COMPARE(child.data["result"].object()["text"],"CHILD_FINISHED");
        for(auto it=events.begin();it!=events.end();++it){CTEST_CHECK_MESSAGE(observed.contains(it->first),(it->first).c_str());CTEST_COMPARE(observed[it->first].model,"model://fixture");}
        const auto stop=observed["SubagentStop"];CTEST_CHECK(stop.messages.size()>=3);CTEST_COMPARE(stop.messages[stop.messages.size()-2].text,"CHILD_FINISHED");
        CTEST_COMPARE(engine.session(parent.id).messages.size(),0);
    }
    void toolAndPermissionHooksRespectHostPolicy() {
        agent_ctest::Workspace work;auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work.path());
        a::CommandHookOptions limits;limits.workingDirectory=work.path();a::ToolRunnerOptions options;options.hookModel=model;options.hookModelName="model://fixture";
        options.hooks={a::CommandHooks(settings("PreToolUse",prompt()),limits).callback()};
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::AcceptEdits,std::vector<a::PermissionRule>{{"Write",a::PermissionBehavior::Deny}});
        const a::ToolCall call{"id","Write",{{"path","forbidden.txt"},{"content","x"}}};const a::ToolContext context{"s","r",work.path()};
        CTEST_CHECK(a::ToolRunner(registry,policy,options).run(call,context).isError);CTEST_COMPARE(model->requests.size(),1);CTEST_CHECK(!agent_ctest::exists(work.join("forbidden.txt")));
        model->next=[](const auto&,const auto&,const auto&){return a::ModelReply{"{\"ok\":false,\"reason\":\"PROMPT_DENY\"}"};};
        options.hooks={a::CommandHooks(settings("PermissionRequest",prompt()),limits).callback()};
        for(bool broker:{false,true}) {
            options.permissionRequests=broker?std::make_shared<a::PermissionRequests>():nullptr;
            try{(void)a::ToolRunner(registry,std::make_shared<a::RulePolicy>(),options).run(call,context);agent_ctest::fail(__FILE__, __LINE__, "Prompt denial did not interrupt the request");}
            catch(const Error& error){CTEST_COMPARE(error.code(),ErrorCode::Cancelled);}
            CTEST_CHECK(!agent_ctest::exists(work.join("forbidden.txt")));
        }
    }
    void promptUsesHistoryAndSchemaWithoutExecutingPendingTools() {
        agent_ctest::Workspace work;auto model=std::make_shared<Model>();auto value=input(model,work.path());
        a::CommandHookOptions options;options.workingDirectory=work.path();
        const auto result=a::CommandHooks(settings("PreToolUse",prompt()),options).callback()(value,{});
        CTEST_COMPARE(diagnostic(result)["outcome"],"success");CTEST_CHECK(!result.block&&!result.stop);CTEST_COMPARE(model->requests.size(),1);
        const auto request=model->requests.front();CTEST_COMPARE(request.model,"model://fixture");
        CTEST_COMPARE(request.responseSchema["properties"].object()["ok"].object()["type"],"boolean");
        CTEST_CHECK(request.enableThinking.has_value()&&!*request.enableThinking);CTEST_CHECK(request.systemPromptOnly);CTEST_COMPARE(request.toolChoice,"none");
        CTEST_COMPARE(request.messages.front().text,"HISTORY");
        CTEST_COMPARE(request.messages[2].role,a::MessageRole::Tool);CTEST_COMPARE(request.messages[2].toolCallId,"call");
        CTEST_CHECK(request.messages.back().text.contains("MODEL_DATA"));CTEST_CHECK(request.messages.back().text.contains("PreToolUse"));
        CTEST_COMPARE(value.modelContext->session->messages.size(),2);CTEST_CHECK(!agent_ctest::exists(work.join("file.txt")));
    }
    void falseBlocksContinuationAndInvalidOutputIsNotAValidDecision() {
        agent_ctest::Workspace work;auto model=std::make_shared<Model>();auto value=input(model,work.path());
        a::CommandHookOptions options;options.workingDirectory=work.path();
        model->next=[](const auto&,const auto&,const auto&){return a::ModelReply{"{\"ok\":false,\"reason\":\"NOT_VERIFIED\"}"};};
        auto result=a::CommandHooks(settings("PreToolUse",prompt()),options).callback()(value,{});
        CTEST_CHECK(result.block&&result.stop);CTEST_COMPARE(result.stopReason,"NOT_VERIFIED");
        for(const std::string& text:{"not JSON","[]","{\"ok\":\"false\"}","{\"ok\":false,\"reason\":42}","{\"ok\":true,\"permissionDecision\":\"allow\"}"}) {
            model->next=[text](const auto&,const auto&,const auto&){return a::ModelReply{text};};
            result=a::CommandHooks(settings("PreToolUse",prompt()),options).callback()(value,{});
            CTEST_COMPARE(diagnostic(result)["outcome"],"non_blocking_error");CTEST_CHECK(!result.block&&!result.stop&&!result.permission);
        }
    }
    void timeoutCancelsOnlyEvaluatorAndExternalCancellationPropagates() {
        agent_ctest::Workspace work;auto model=std::make_shared<Model>();auto value=input(model,work.path());
        a::CommandHookOptions options;options.workingDirectory=work.path();
        model->next=[](const auto&,const CancellationToken& token,const auto&){while(!token.isCancelled())std::this_thread::sleep_for(2ms);token.throwIfCancelled();return a::ModelReply{};};
        auto hook=prompt();hook["timeout"]=0.04;CancellationToken parent;
        const auto result=a::CommandHooks(settings("PreToolUse",hook),options).callback()(value,parent);
        CTEST_CHECK(!parent.isCancelled());CTEST_COMPARE(diagnostic(result)["outcome"],"cancelled");CTEST_COMPARE(diagnostic(result)["error_code"],"timeout");
        hook["timeout"]=5;auto callback=a::CommandHooks(settings("PreToolUse",hook),options).callback();
        auto pending=std::async(std::launch::async,[&]{return callback(value,parent);});
        std::this_thread::sleep_for(20ms);parent.cancel();CTEST_CHECK(pending.wait_for(500ms)==std::future_status::ready);
        try{(void)pending.get();agent_ctest::fail(__FILE__, __LINE__, "Parent cancellation was ignored");}catch(const Error& error){CTEST_COMPARE(error.code(),ErrorCode::Cancelled);}
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    ModelHooksTests tests;
    runner.run("configurationAndMissingModelAreExplicit", [&] { tests.configurationAndMissingModelAreExplicit(); });
    runner.run("argumentsAreSubstitutedOnceAndAfterToolUsesActualObservation", [&] { tests.argumentsAreSubstitutedOnceAndAfterToolUsesActualObservation(); });
    runner.run("limitsRejectContextAndOutputWithoutApprovingAnything", [&] { tests.limitsRejectContextAndOutputWithoutApprovingAnything(); });
    runner.run("deduplicationOnceAndSharedConcurrencyLimits", [&] { tests.deduplicationOnceAndSharedConcurrencyLimits(); });
    runner.run("engineLifecycleGetsSnapshotAndStopFalseCancelsWithoutRecursion", [&] { tests.engineLifecycleGetsSnapshotAndStopFalseCancelsWithoutRecursion(); });
    runner.run("taskTransactionsAndSubagentHooksUseTheirHostModel", [&] { tests.taskTransactionsAndSubagentHooksUseTheirHostModel(); });
    runner.run("toolAndPermissionHooksRespectHostPolicy", [&] { tests.toolAndPermissionHooksRespectHostPolicy(); });
    runner.run("promptUsesHistoryAndSchemaWithoutExecutingPendingTools", [&] { tests.promptUsesHistoryAndSchemaWithoutExecutingPendingTools(); });
    runner.run("falseBlocksContinuationAndInvalidOutputIsNotAValidDecision", [&] { tests.falseBlocksContinuationAndInvalidOutputIsNotAValidDecision(); });
    runner.run("timeoutCancelsOnlyEvaluatorAndExternalCancellationPropagates", [&] { tests.timeoutCancelsOnlyEvaluatorAndExternalCancellationPropagates(); });
    return runner.result();
}
