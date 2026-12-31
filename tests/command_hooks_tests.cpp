#include <algorithm>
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
#include <AgentText.h>
#include <AgentFiles.h>
#include "iiMultimodalAgent/agent/CommandHooks.h"
#include "iiMultimodalAgent/agent/Engine.h"
#include "iiMultimodalAgent/agent/Subagents.h"
#include "CTestSupport.h"
#include "EventWait.h"
#include <future>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
ii::json::Object config(const std::string& event,const std::string& command,const std::string& matcher="*") {
    return {{"hooks",ii::json::Object{{event,ii::json::Array{ii::json::Object{{"matcher",matcher},
        {"hooks",ii::json::Array{ii::json::Object{{"type","command"},{"command",command}}}}}}}}}};
}
ii::json::Object commands(const std::string& event,const ii::json::Array& hooks) {
    return {{"hooks",ii::json::Object{{event,ii::json::Array{ii::json::Object{{"hooks",hooks}}}}}}};
}
std::string output(const ii::json::Object& object) {
    auto json=std::string(ii::json::serialize(object));agent_text::substitute(json,"'","'\\''");
    return "printf '%s\\n' '"+json+"'";
}
ii::json::Object pre(std::string permission,ii::json::Object input={}) {
    ii::json::Object value{{"hookEventName","PreToolUse"},{"permissionDecision",permission}};
    if(!input.empty())value["updatedInput"]=input;
    return {{"hookSpecificOutput",value}};
}
std::shared_ptr<a::ToolRegistry> files(const std::string& root) {
    auto r=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*r,root);return r;
}
}
class CommandHooksTests final {
public:
    void permissionRequestDecisionsKeepTheirOwnInputAndUpdates() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();
        const ii::json::Array updates{ii::json::Object{{"type","addRules"},{"destination","session"},{"behavior","allow"},{"rules",ii::json::Array{ii::json::Object{{"toolName","Write"}}}}}};
        auto reply=[](const ii::json::Object& decision){return output({{"hookSpecificOutput",ii::json::Object{{"hookEventName","PermissionRequest"},{"decision",decision}}}});};
        const auto allow=reply({{"behavior","allow"},{"updatedInput",ii::json::Object{{"path","target.txt"},{"content","CONTENTS"}}},{"updatedPermissions",updates}});
        a::CommandHooks hooks(config("PermissionRequest","cat > request.json; "+allow,"Write|Edit"),options);
        a::HookInput input{a::HookKind::PermissionRequest,"session","run",{"id","Write",{{"path","source.txt"},{"content","ORIGINAL"}}},{},{},
            {{"permission_mode","default"},{"permission_suggestions",updates},{"transcript_path","/private/transcript.jsonl"}}};
        const auto result=hooks.callback()(input,{});CTEST_CHECK(result.permissionResponse);CTEST_CHECK(!result.block);
        CTEST_COMPARE(result.permissionResponse->behavior,a::PermissionBehavior::Allow);CTEST_COMPARE(result.permissionResponse->updatedPermissions,updates);
        CTEST_COMPARE(result.permissionResponse->updatedArguments->field("content"),"CONTENTS");
        iiFileProvider::native::Device payload(false); const auto payloadPathForIO=iiFileProvider::fsio::path(work.join("request.json"));CTEST_CHECK(agent_files::openRead(payload,payloadPathForIO));const auto body=ii::json::read_document(agent_files::read(payload,payload.size())).value_or(ii::json::Item{}).object();
        CTEST_COMPARE(body["permission_suggestions"],updates);CTEST_COMPARE(body["tool_input"],input.call.arguments);CTEST_COMPARE(body["hook_event_name"],"PermissionRequest");
        // Different completion times, not configuration order. A later denial
        // must not mix into the earlier allow's input/update payload.
        a::CommandHooks race(commands("PermissionRequest",ii::json::Array{
            ii::json::Object{{"type","command"},{"command","sleep .15; "+reply({{"behavior","deny"},{"interrupt",true}})}},
            ii::json::Object{{"type","command"},{"command",allow}}}),options);
        const auto first=race.callback()(input,{});CTEST_CHECK(first.permissionResponse);CTEST_COMPARE(first.permissionResponse->behavior,a::PermissionBehavior::Allow);
        CTEST_CHECK(!first.stop&&!first.block&&!first.permissionResponse->interrupt);CTEST_COMPARE(first.permissionResponse->updatedPermissions,updates);
    }
    void permissionRequestErrorsAndNonzeroExitCannotGrantAccess() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();
        auto reply=[](ii::json::Object decision){return output({{"hookSpecificOutput",ii::json::Object{{"hookEventName","PermissionRequest"},{"decision",decision}}}});};
        const a::HookInput input{a::HookKind::PermissionRequest,"s","r",{"id","Write",{}},{},{}};
        for(const ii::json::Object decision:{ii::json::Object{{"behavior","ask"}},ii::json::Object{{"behavior","allow"},{"interrupt",true}},
            ii::json::Object{{"behavior","deny"},{"updatedInput",ii::json::Object{}}},ii::json::Object{{"behavior","allow"},{"updatedInput",ii::json::Array{}}},
            ii::json::Object{{"behavior","allow"},{"updatedPermissions",ii::json::Array{ii::json::Object{{"type","unknown"}}}}},
            ii::json::Object{{"behavior","allow"},{"updatedPermissions",ii::json::Array{ii::json::Object{{"type","setMode"},{"mode","auto"},{"destination","session"}}}}}}) {
            const auto result=a::CommandHooks(config("PermissionRequest",reply(decision)),options).callback()(input,{});
            CTEST_CHECK(!result.permissionResponse);CTEST_COMPARE(result.diagnostics.back().object()["outcome"],"non_blocking_error");
        }
        const auto denied=a::CommandHooks(config("PermissionRequest",reply({{"behavior","allow"}})+"; printf EXIT_DENIED >&2; exit 2"),options).callback()(input,{});
        CTEST_CHECK(denied.permissionResponse);CTEST_COMPARE(denied.permissionResponse->behavior,a::PermissionBehavior::Deny);CTEST_COMPARE(denied.permissionResponse->message,"EXIT_DENIED");
        const auto failure=a::CommandHooks(config("PermissionRequest",reply({{"behavior","allow"}})+"; exit 1"),options).callback()(input,{});
        CTEST_CHECK(!failure.permissionResponse);CTEST_COMPARE(failure.diagnostics.back().object()["outcome"],"non_blocking_error");
        auto registry=files(work.path());a::ToolRunnerOptions runner;runner.hooks={a::CommandHooks(config("PermissionRequest",reply({{"behavior","allow"},
            {"updatedInput",ii::json::Object{{"path","actual.txt"},{"content","ACTUAL"}}}})),options).callback()};
        const auto result=a::ToolRunner(registry,std::make_shared<a::RulePolicy>(),runner).run({"id","Write",{{"path","original.txt"},{"content","ORIGINAL"}}},{"s","r",work.path()});
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(!agent_ctest::exists(work.join("original.txt")));iiFileProvider::native::Device actual(false); const auto actualPathForIO=iiFileProvider::fsio::path(work.join("actual.txt"));CTEST_CHECK(agent_files::openRead(actual,actualPathForIO));CTEST_COMPARE(agent_files::read(actual,actual.size()),"ACTUAL");
    }
    void inputAndSessionLifecyclePayloadsPreserveContextAndControlBoundaries() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();
        const auto response=output({{"decision","block"},{"reason","IGNORED_START_REASON"},{"continue",false},
            {"hookSpecificOutput",ii::json::Object{{"hookEventName","SessionStart"},{"additionalContext","START_CONTEXT"},{"initialUserMessage","INITIAL_PROMPT"}}}});
        a::CommandHooks start(config("SessionStart","cat > start.json; "+response,"startup|compact"),options);
        a::HookInput input{a::HookKind::SessionStart,"session","run",{}, {},{},{{"source","resume"},{"model","model://fixture"}}};
        CTEST_CHECK(start.callback()(input,{}).diagnostics.empty());
        input.context["source"]="startup";const auto result=start.callback()(input,{});
        CTEST_COMPARE(result.feedback,"START_CONTEXT");CTEST_CHECK(result.initialUserMessage);CTEST_COMPARE(*result.initialUserMessage,"INITIAL_PROMPT");
        iiFileProvider::native::Device saved(false); const auto savedPathForIO=iiFileProvider::fsio::path(work.join("start.json"));CTEST_CHECK(agent_files::openRead(saved,savedPathForIO));const auto body=ii::json::read_document(agent_files::read(saved,saved.size())).value_or(ii::json::Item{}).object();
        CTEST_COMPARE(body["source"],"startup");CTEST_COMPARE(body["model"],"model://fixture");CTEST_COMPARE(body["hook_event_name"],"SessionStart");
        a::CommandHooks failed(config("SessionStart","printf 'START_ERROR' >&2; exit 2"),options);
        const auto error=failed.callback()(input,{});CTEST_CHECK(!error.block);CTEST_CHECK(error.feedback.empty());
        CTEST_COMPARE(error.diagnostics.back().object()["outcome"],"non_blocking_error");
        a::CommandHooks plain(config("UserPromptSubmit","cat > prompt.json; printf 'PROMPT_CONTEXT'"),options);
        input.kind=a::HookKind::UserPromptSubmit;input.text="/inspect 'two words'\n$(touch INJECTED)";
        CTEST_COMPARE(plain.callback()(input,{}).feedback,"PROMPT_CONTEXT");
        iiFileProvider::native::Device prompt(false); const auto promptPathForIO=iiFileProvider::fsio::path(work.join("prompt.json"));CTEST_CHECK(agent_files::openRead(prompt,promptPathForIO));
        CTEST_COMPARE(ii::json::read_document(agent_files::read(prompt,prompt.size())).value_or(ii::json::Item{}).object()["prompt"],input.text);CTEST_CHECK(!agent_ctest::exists(work.join("INJECTED")));
        a::CommandHooks denied(config("UserPromptSubmit","printf 'PROMPT_DENIED' >&2; exit 2"),options);
        const auto blocked=denied.callback()(input,{});CTEST_CHECK(blocked.block);CTEST_COMPARE(blocked.feedback,"PROMPT_DENIED");
        a::CommandHooks stopped(config("UserPromptSubmit",output({{"continue",false},{"stopReason","PROMPT_STOPPED"}})),options);
        const auto stop=stopped.callback()(input,{});CTEST_CHECK(stop.stop);CTEST_CHECK(!stop.block);CTEST_COMPARE(stop.stopReason,"PROMPT_STOPPED");
    }
    void receivesJsonOnStdinAndDoesNotInterpolateToolInput() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();
        const auto command="IFS= read -r payload; printf '%s' \"$payload\" > received.json; printf '%s' \"$CLAUDE_PROJECT_DIR\" > project.txt";
        a::CommandHooks hooks(config("PreToolUse",command,"Write|Edit"),options);
        const std::string untrusted="$(touch INJECTED) `touch ALSO_INJECTED` ' \"\n한글";
        a::HookInput input{a::HookKind::BeforeTool,"session","run",{"call","Write",{{"path","out.txt"},{"content",untrusted}}},{},{}};
        auto result=hooks.callback()(input,{});CTEST_CHECK(!result.block);
        iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(work.join("received.json"));CTEST_CHECK(agent_files::openRead(f,fPathForIO));const auto json=ii::json::read_document(agent_files::read(f,f.size())).value_or(ii::json::Item{}).object();
        CTEST_COMPARE(json["hook_event_name"].text(),std::string("PreToolUse"));CTEST_COMPARE(json["session_id"].text(),std::string("session"));
        CTEST_COMPARE(json["tool_use_id"].text(),std::string("call"));CTEST_COMPARE(json["tool_input"].object()["content"].text(),untrusted);
        CTEST_CHECK(!agent_ctest::exists(work.join("INJECTED")));CTEST_CHECK(!agent_ctest::exists(work.join("ALSO_INJECTED")));
        iiFileProvider::native::Device p(false); const auto pPathForIO=iiFileProvider::fsio::path(work.join("project.txt"));CTEST_CHECK(agent_files::openRead(p,pPathForIO));CTEST_COMPARE(std::string(agent_files::read(p,p.size())),work.path());
        const auto described=ii::json::serialize(hooks.describe());CTEST_CHECK(!described.contains("received.json"));
    }
    void changedInputIsValidatedAndHookAllowCannotOverrideHostRules() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();
        auto registry=files(work.path());auto rewrite=pre("allow",{{"path","changed.txt"},{"content","CHANGED"}});
        a::CommandHooks hooks(config("PreToolUse",output(rewrite)),options);
        a::ToolRunner runner(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::DontAsk),{{hooks.callback()}});
        a::ToolContext context{"session","run",work.path()};auto result=runner.run({"write","Write",{{"path","original.txt"},{"content","ORIGINAL"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(agent_ctest::exists(work.join("changed.txt")));CTEST_CHECK(!agent_ctest::exists(work.join("original.txt")));
        for(auto behavior:{a::PermissionBehavior::Deny,a::PermissionBehavior::Ask}) {
            a::ToolRunner restricted(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::DontAsk,std::vector<a::PermissionRule>{{"Write",behavior}}),{{hooks.callback()}});
            CTEST_CHECK(restricted.run({"blocked","Write",{{"path","other.txt"},{"content","forbidden"}}},context).isError);
        }
        auto invalid=pre("allow",{{"path",7},{"content","invalid"}});
        a::CommandHooks bad(config("PreToolUse",output(invalid)),options);
        a::ToolRunner invalidRunner(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),{{bad.callback()}});
        CTEST_CHECK(invalidRunner.run({"invalid","Write",{{"path","safe.txt"},{"content","SAFE"}}},context).isError);
    }
    void exitTwoBlocksAndOtherExitIsNonBlocking() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();
        a::ToolContext context{"session","run",work.path()};auto registry=files(work.path());
        a::CommandHooks blocked(config("PreToolUse","printf 'POLICY_BLOCK' >&2; exit 2"),options);
        a::ToolRunner deny(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),{{blocked.callback()}});
        auto result=deny.run({"deny","Write",{{"path","blocked.txt"},{"content","X"}}},context);
        CTEST_CHECK(result.isError);CTEST_CHECK(result.text.contains("POLICY_BLOCK"));CTEST_CHECK(!agent_ctest::exists(work.join("blocked.txt")));
        a::CommandHooks failure(config("PreToolUse","printf 'DIAGNOSTIC' >&2; exit 1"),options);
        a::ToolRunner allow(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),{{failure.callback()}});
        result=allow.run({"allow","Write",{{"path","allowed.txt"},{"content","X"}}},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(agent_ctest::exists(work.join("allowed.txt")));
    }
    void unmatchedHookDoesNotSerializeLargeToolResults() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();options.maxInputBytes=32;
        a::CommandHooks hooks(config("PreToolUse","exit 0","Write"),options);
        a::HookInput input{a::HookKind::AfterTool,"session","run",{"read","Read",{{"path","large.txt"}}},{std::string(10000,'x')},{}};
        a::HookResult result;
        try {result=hooks.callback()(input,{});}catch(const std::exception& e){agent_ctest::fail(__FILE__, __LINE__, e.what());}
        CTEST_CHECK(result.diagnostics.empty());
    }
    void onceAndParallelHooksHaveRealProcessSemantics() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();options.timeoutMs=2000;options.maxConcurrentProcesses=2;
        ii::json::Array list;
        list.push_back(ii::json::Object{{"type","command"},{"command","touch first; while [ ! -f second ]; do sleep .01; done; printf A >> counts"},{"once",true}});
        list.push_back(ii::json::Object{{"type","command"},{"command","touch second; while [ ! -f first ]; do sleep .01; done; printf B >> counts"},{"once",true}});
        a::CommandHooks hooks(commands("PreToolUse",list),options);
        a::HookInput input{a::HookKind::BeforeTool,"session","run",{"call","Write",{{"path","out.txt"}}},{},{}};
        const auto result=hooks.callback()(input,{});CTEST_COMPARE(result.diagnostics.size(),2);
        for(const auto& d:result.diagnostics)CTEST_COMPARE(d.object()["outcome"].text(),std::string("success"));
        CTEST_CHECK(hooks.callback()(input,{}).diagnostics.empty());
        iiFileProvider::native::Device count(false); const auto countPathForIO=iiFileProvider::fsio::path(work.join("counts"));CTEST_CHECK(agent_files::openRead(count,countPathForIO));CTEST_COMPARE(agent_files::read(count,count.size()).size(),2);count.close();
        input.sessionId="another";CTEST_COMPARE(hooks.callback()(input,{}).diagnostics.size(),2);
        CTEST_CHECK(agent_files::openRead(count,countPathForIO));CTEST_COMPARE(agent_files::read(count,count.size()).size(),4);
    }
    void cancellationTimeoutAndOutputLimitStopOwnedProcesses() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();options.timeoutMs=60;
        a::HookInput input{a::HookKind::BeforeTool,"session","run",{"call","Write",{}},{},{}};
        a::CommandHooks timeout(config("PreToolUse","(sleep 1; printf LEAK > leaked.txt) & wait"),options);
        auto result=timeout.callback()(input,{});CTEST_COMPARE(result.diagnostics.back().object()["error_code"].text(),std::string("timeout"));
        agent_ctest::processFor(1100);CTEST_CHECK(!agent_ctest::exists(work.join("leaked.txt")));
        options.timeoutMs=5000;options.maxOutputBytes=1024;
        a::CommandHooks flood(config("PreToolUse","yes OUTPUT"),options);
        result=flood.callback()(input,{});CTEST_COMPARE(result.diagnostics.back().object()["error_code"].text(),std::string("resource_limit"));
        a::CommandHooks cancel(config("PreToolUse","touch started; sleep 30"),options);CancellationToken token;
        auto future=std::async(std::launch::async,[&]{return cancel.callback()(input,token);});
        CTEST_WAIT_VERIFY(agent_ctest::exists(work.join("started")),3000);token.cancel();
        CTEST_CHECK(future.wait_for(std::chrono::seconds(2))==std::future_status::ready);
        try {future.get();agent_ctest::fail(__FILE__, __LINE__, "Cancelled hook completed normally");}catch(const Error& e){CTEST_COMPARE(e.code(),ErrorCode::Cancelled);}
    }
    void jsonPrecedesExitFallbackAndInvalidConfigurationIsRejected() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();
        a::HookInput input{a::HookKind::BeforeTool,"session","run",{"call","Write",{}},{},{}};
        a::CommandHooks valid(config("PreToolUse",output(pre("allow"))+"; exit 2"),options);
        const auto result=valid.callback()(input,{});CTEST_CHECK(!result.block);CTEST_CHECK(result.permission);CTEST_COMPARE(result.permission->behavior,a::PermissionBehavior::Allow);
        auto wrong=pre("allow");wrong["hookSpecificOutput"]=ii::json::Object{{"hookEventName","Stop"},{"permissionDecision","allow"}};
        a::CommandHooks invalid(config("PreToolUse",output(wrong)),options);
        const auto failed=invalid.callback()(input,{});CTEST_CHECK(!failed.permission);CTEST_COMPARE(failed.diagnostics.back().object()["outcome"].text(),std::string("non_blocking_error"));
        CTEST_THROWS(Error,a::CommandHooks(config("Notification","exit 0"),options));
        CTEST_THROWS(Error,a::CommandHooks(config("PreToolUse","exit 0","["),options));
        CTEST_THROWS(Error,a::CommandHooks(commands("PreToolUse",{ii::json::Object{{"type","command"},{"command","exit 0"},{"async","true"}}}),options));
    }
    void invalidUtf8IsReportedWithoutApplyingControl() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();
        for(const auto command:{"printf '\\377'; exit 2","printf '\\342'; exit 2"}) {
            a::CommandHooks hooks(config("PreToolUse",command),options);
            const auto result=hooks.callback()({a::HookKind::BeforeTool,"session","run",{"call","Write",{}},{},{}},{});
            CTEST_CHECK(!result.block);
            CTEST_COMPARE(result.diagnostics.back().object()["error_code"].text(),std::string("invalid_argument"));
        }
    }
    void conditionalAllowIsLocalToOneInvocationAndRespectsPlan() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();
        auto settings=commands("PreToolUse",{ii::json::Object{{"type","command"},{"command",output(pre("allow"))},{"if","Write(allowed.txt)"}}});
        a::CommandHooks hooks(settings,options);auto registry=files(work.path());a::ToolContext context{"session","run",work.path()};
        a::ToolRunner runner(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::DontAsk),{{hooks.callback()}});
        auto allowed=runner.run({"allowed","Write",{{"path","allowed.txt"},{"content","OK"}}},context);
        CTEST_CHECK_MESSAGE(!allowed.isError,(allowed.text).c_str());
        CTEST_CHECK(runner.run({"denied","Write",{{"path","denied.txt"},{"content","NO"}}},context).isError);
        CTEST_CHECK(!agent_ctest::exists(work.join("denied.txt")));CTEST_CHECK(context.allowedTools.empty());
        a::ToolRunner plan(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Plan),{{hooks.callback()}});
        CTEST_CHECK(plan.run({"planned","Write",{{"path","allowed.txt"},{"content","NO"}}},context).isError);
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(work.join("allowed.txt"));CTEST_CHECK(agent_files::openRead(file,filePathForIO));CTEST_COMPARE(agent_files::read(file,file.size()),std::string("OK"));
    }
    void stopCommandsReviseThenCancelWithTheirOwnReason() {
        class Model final:public a::Model {
        public:
            int calls=0;
            a::ModelReply generate(const a::ModelRequest&,const CancellationToken&,const TextCallback&) override {
                return {++calls==1?"first":"revised",{}};
            }
        };
        agent_ctest::Workspace root;CTEST_CHECK(iiFileProvider::fsio::createDirectoryExclusive(root.join("work")));const auto workspace=root.join("work");
        a::CommandHookOptions options;options.workingDirectory=workspace;
        const auto block=output({{"decision","block"},{"reason","REVISE_FROM_HOOK"}});
        a::CommandHooks hooks(config("Stop","cat >> stop-input.jsonl; if [ ! -f revised ]; then touch revised; "+block+"; fi"),options);
        auto model=std::make_shared<Model>();a::EngineOptions engineOptions{.decision={.enabled=false}};engineOptions.sessionsDirectory=root.join("state");engineOptions.hooks={hooks.callback()};
        a::Engine engine(model,files(workspace),std::make_shared<a::RulePolicy>(),engineOptions);
        const auto session=engine.createSession("model://test",workspace);
        const auto result=engine.run({session.id,"answer"}).result.get();
        CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_COMPARE(result.text,std::string("revised"));CTEST_COMPARE(model->calls,2);
        iiFileProvider::native::Device log(false); const auto logPathForIO=iiFileProvider::fsio::path(root.join("work/stop-input.jsonl"));CTEST_CHECK(agent_files::openRead(log,logPathForIO));
        const auto first=ii::json::read_document(agent_files::line(log,1048576)).value_or(ii::json::Item{}).object(),second=ii::json::read_document(agent_files::line(log,1048576)).value_or(ii::json::Item{}).object();
        CTEST_CHECK(!first["stop_hook_active"].flag());CTEST_CHECK(second["stop_hook_active"].flag());
        CTEST_COMPARE(first["last_assistant_message"].text(),std::string("first"));
        CTEST_COMPARE(first["transcript_path"].text(),engine.transcriptPath(session.id));CTEST_CHECK(agent_ctest::exists(engine.transcriptPath(session.id)));
        a::CommandHooks cancellation(config("Stop",output({{"continue",false},{"stopReason","EXPLICIT_STOP"},{"reason","UNRELATED"}})),options);
        engineOptions.hooks={cancellation.callback()};engineOptions.sessionsDirectory=root.join("cancel-state");
        a::Engine cancelled(model,files(workspace),std::make_shared<a::RulePolicy>(),engineOptions);
        const auto cancelSession=cancelled.createSession("model://test",workspace);
        const auto stopped=cancelled.run({cancelSession.id,"stop"}).result.get();
        CTEST_COMPARE(stopped.status,a::RunStatus::Cancelled);CTEST_CHECK(ii::json::serialize(a::toJson(stopped)).contains("EXPLICIT_STOP"));
    }
    void subagentCommandsHaveChildIdentityAndForwardDiagnostics() {
        class Model final:public a::Model {
        public:a::ModelReply generate(const a::ModelRequest&,const CancellationToken&,const TextCallback&) override {return {"CHILD_DONE",{}};}
        };
        agent_ctest::Workspace root;const auto workspace=root.join("work");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(workspace));
        auto settings=config("SubagentStart","cat >> child.jsonl","general-purpose");
        auto entries=settings["hooks"].object();entries["SubagentStop"]=config("SubagentStop","cat >> child.jsonl","general-purpose")["hooks"].object()["SubagentStop"];
        settings["hooks"]=entries;a::CommandHookOptions options;options.workingDirectory=workspace;a::CommandHooks hooks(settings,options);
        a::EngineOptions engineOptions{.decision={.enabled=false}};engineOptions.sessionsDirectory=root.join("parents");engineOptions.hooks={hooks.callback()};
        a::SubagentOptions subOptions;subOptions.workingDirectory=workspace;subOptions.stateDirectory=root.join("children");
        a::Subagents subagents(std::make_shared<Model>(),files(workspace),std::make_shared<a::RulePolicy>(),engineOptions,subOptions);
        const auto parent=a::SessionStore(engineOptions.sessionsDirectory).create("model://test","",workspace);
        a::ToolContext context{parent.id,"parent-run",workspace};context.sessionSnapshot=std::make_shared<a::Session>(parent);
        std::vector<std::string> diagnostics;context.progress=[&](const ii::json::Object& value) {
            const auto event=value["event"].object();if(event["event"]=="hook")diagnostics.push_back(event["data"].object()["hook_event_name"].text());
        };
        const auto result=subagents.run(context,{{"prompt","answer"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
        CTEST_CHECK(std::ranges::contains(diagnostics, "SubagentStart"));CTEST_CHECK(std::ranges::contains(diagnostics, "SubagentStop"));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(workspace+"/child.jsonl");CTEST_CHECK(agent_files::openRead(file,filePathForIO));
        const auto start=ii::json::read_document(agent_files::line(file,1048576)).value_or(ii::json::Item{}).object(),stop=ii::json::read_document(agent_files::line(file,1048576)).value_or(ii::json::Item{}).object();
        CTEST_COMPARE(start["hook_event_name"].text(),std::string("SubagentStart"));CTEST_COMPARE(stop["hook_event_name"].text(),std::string("SubagentStop"));
        CTEST_COMPARE(start["session_id"],stop["session_id"]);CTEST_CHECK(start["session_id"].text()!=parent.id);
        CTEST_COMPARE(start["parent_session_id"].text(),parent.id);CTEST_COMPARE(start["transcript_path"],stop["transcript_path"]);
        CTEST_CHECK(agent_ctest::exists(start["transcript_path"].text()));CTEST_COMPARE(stop["last_assistant_message"].text(),std::string("CHILD_DONE"));
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    CommandHooksTests tests;
    runner.run("permissionRequestDecisionsKeepTheirOwnInputAndUpdates", [&] { tests.permissionRequestDecisionsKeepTheirOwnInputAndUpdates(); });
    runner.run("permissionRequestErrorsAndNonzeroExitCannotGrantAccess", [&] { tests.permissionRequestErrorsAndNonzeroExitCannotGrantAccess(); });
    runner.run("inputAndSessionLifecyclePayloadsPreserveContextAndControlBoundaries", [&] { tests.inputAndSessionLifecyclePayloadsPreserveContextAndControlBoundaries(); });
    runner.run("receivesJsonOnStdinAndDoesNotInterpolateToolInput", [&] { tests.receivesJsonOnStdinAndDoesNotInterpolateToolInput(); });
    runner.run("changedInputIsValidatedAndHookAllowCannotOverrideHostRules", [&] { tests.changedInputIsValidatedAndHookAllowCannotOverrideHostRules(); });
    runner.run("exitTwoBlocksAndOtherExitIsNonBlocking", [&] { tests.exitTwoBlocksAndOtherExitIsNonBlocking(); });
    runner.run("unmatchedHookDoesNotSerializeLargeToolResults", [&] { tests.unmatchedHookDoesNotSerializeLargeToolResults(); });
    runner.run("onceAndParallelHooksHaveRealProcessSemantics", [&] { tests.onceAndParallelHooksHaveRealProcessSemantics(); });
    runner.run("cancellationTimeoutAndOutputLimitStopOwnedProcesses", [&] { tests.cancellationTimeoutAndOutputLimitStopOwnedProcesses(); });
    runner.run("jsonPrecedesExitFallbackAndInvalidConfigurationIsRejected", [&] { tests.jsonPrecedesExitFallbackAndInvalidConfigurationIsRejected(); });
    runner.run("invalidUtf8IsReportedWithoutApplyingControl", [&] { tests.invalidUtf8IsReportedWithoutApplyingControl(); });
    runner.run("conditionalAllowIsLocalToOneInvocationAndRespectsPlan", [&] { tests.conditionalAllowIsLocalToOneInvocationAndRespectsPlan(); });
    runner.run("stopCommandsReviseThenCancelWithTheirOwnReason", [&] { tests.stopCommandsReviseThenCancelWithTheirOwnReason(); });
    runner.run("subagentCommandsHaveChildIdentityAndForwardDiagnostics", [&] { tests.subagentCommandsHaveChildIdentityAndForwardDiagnostics(); });
    return runner.result();
}
