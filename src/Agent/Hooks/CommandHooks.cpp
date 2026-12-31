#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include <semaphore>
#include <AgentWorkers.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <algorithm>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <memory>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/CommandHooks.h>
#include <iiMultimodalAgent/agent/McpResult.h>
#include <iiMultimodalAgent/agent/HttpHook.h>
#include <iiMultimodalAgent/agent/ModelHook.h>
#include <iiMultimodalAgent/agent/PermissionRules.h>
#include <iiMultimodalAgent/agent/PermissionRulesInternal.h>
#include <iiMultimodalAgent/agent/PermissionResponses.h>
#include <iiMultimodalAgent/agent/ShellProcess.h>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool value,const std::string& message,ErrorCode code=ErrorCode::InvalidArgument) {
    if(!value)throw Error(code,message);
}
void keys(const ii::json::Object& object,const std::vector<std::string>& known) {
    for(auto i=object.begin();i!=object.end();++i)require(std::ranges::contains(known, i->first),"Unsupported command hook field: "+i->first);
}
std::string string(const ii::json::Item& value,int limit=65536) {
    require(value.is_text()&&!value.text().contains('\0')&&value.text().size()<=limit,"Invalid hook string");return value.text();
}
std::string text(const std::string& bytes) {
    const std::string result=bytes;const bool decoderInvalid=!ii::core::valid_utf8(result);
    require(!decoderInvalid,"Hook output is not UTF-8");return result;
}
std::string eventName(const HookInput& input) {
    switch(input.kind) {
    case HookKind::BeforeTool:return "PreToolUse";
    case HookKind::AfterTool:return input.result.isError?"PostToolUseFailure":"PostToolUse";
    case HookKind::Stop:return "Stop";
    case HookKind::BeforeCompact:return "PreCompact";
    case HookKind::AfterCompact:return "PostCompact";
    case HookKind::TaskCreated:return "TaskCreated";
    case HookKind::TaskCompleted:return "TaskCompleted";
    case HookKind::SubagentStart:return "SubagentStart";
    case HookKind::SubagentStop:return "SubagentStop";
    case HookKind::BeforeModel:return "BeforeModel";
    case HookKind::AfterModel:return "AfterModel";
    case HookKind::UserPromptSubmit:return "UserPromptSubmit";
    case HookKind::SessionStart:return "SessionStart";
    case HookKind::SessionEnd:return "SessionEnd";
    case HookKind::PermissionRequest:return "PermissionRequest";
    }
    throw Error(ErrorCode::InvalidArgument,"Unknown hook event");
}
void merge(HookResult& target,const HookResult& value,bool request) {
    if(request) {
        // First completed decision owns its whole payload. Later hooks may log
        // diagnostics but cannot mix a deny or new input into that decision.
        if(!target.permissionResponse&&!target.block&&!target.stop) {
            target.permissionResponse=value.permissionResponse;target.block=value.block;target.stop=value.stop;
            target.stopReason=value.stopReason;target.feedback=value.feedback;
        }
        for(const auto& event:value.diagnostics)target.diagnostics.push_back(event);
        return;
    }
    target.block|=value.block;target.stop|=value.stop;
    if(!value.stopReason.empty())target.stopReason=value.stopReason;
    if(!value.feedback.empty()) {if(!target.feedback.empty())target.feedback+='\n';target.feedback+=value.feedback;}
    if(value.updatedArguments)target.updatedArguments=value.updatedArguments;
    if(value.initialUserMessage)target.initialUserMessage=value.initialUserMessage;
    if(value.updatedMCPToolOutput)target.updatedMCPToolOutput=value.updatedMCPToolOutput;
    if(value.permission) {
        auto priority=[](PermissionBehavior b){return b==PermissionBehavior::Deny?3:b==PermissionBehavior::Ask?2:1;};
        if(!target.permission||priority(value.permission->behavior)>=priority(target.permission->behavior))target.permission=value.permission;
    }
    for(const auto& event:value.diagnostics)target.diagnostics.push_back(event);
}
HookResult response(const ii::json::Object& object,const std::string& event,bool& suppress) {
    HookResult result;
    keys(object,{"continue","suppressOutput","stopReason","decision","reason","systemMessage","hookSpecificOutput"});
    for(const auto& key:{"continue","suppressOutput"})if(object.contains(key))require(object[key].is_boolean(),"Hook boolean expected");
    for(const auto& key:{"stopReason","reason","systemMessage"})if(object.contains(key))string(object[key]);
    suppress=object["suppressOutput"].flag();result.stop=object["continue"]==false;
    if(result.stop)result.stopReason=object["stopReason"].text("Stopped by command hook");
    auto permission=[&](const std::string& behavior,const std::string& reason) {
        require(std::set<std::string>{"allow","deny","ask","passthrough"}.contains(behavior),"Unknown hook permission decision");
        if(behavior=="passthrough")return;
        result.permission=PermissionDecision{behavior=="allow"?PermissionBehavior::Allow:behavior=="ask"?PermissionBehavior::Ask:PermissionBehavior::Deny,reason};
        result.block=behavior=="deny";
        if(result.block&&event!="SessionStart"&&event!="SessionEnd")result.feedback=reason.empty()?std::string("Blocked by command hook"):reason;
    };
    if(object.contains("decision")) {
        const auto decision=string(object["decision"]);require(decision=="approve"||decision=="block","Invalid hook decision");
        permission(decision=="approve"?"allow":"deny",object["reason"].text());
    }
    if(object.contains("hookSpecificOutput")) {
        require(object["hookSpecificOutput"].is_object(),"hookSpecificOutput must be an object");const auto specific=object["hookSpecificOutput"].object();
        require(specific["hookEventName"]==event,"Hook output event does not match input event");
        const bool pre=event=="PreToolUse";
        auto known=pre?std::vector<std::string>{"hookEventName","permissionDecision","permissionDecisionReason","updatedInput","additionalContext"}
                      :std::vector<std::string>{"hookEventName","additionalContext"};
        if(event=="SessionStart")known.push_back("initialUserMessage");
        if(event=="PostToolUse")known.push_back("updatedMCPToolOutput");
        if(event=="PermissionRequest")known={"hookEventName","decision"};keys(specific,known);
        if(event=="PermissionRequest") {
            require(specific["decision"].is_object(),"PermissionRequest requires a decision object");const auto decision=specific["decision"].object();
            const auto behavior=string(decision["behavior"]);require(behavior=="allow"||behavior=="deny","PermissionRequest must allow or deny");
            PermissionResponse response;response.behavior=behavior=="allow"?PermissionBehavior::Allow:PermissionBehavior::Deny;
            keys(decision,behavior=="allow"?std::vector<std::string>{"behavior","updatedInput","updatedPermissions"}:std::vector<std::string>{"behavior","message","interrupt"});
            if(decision.contains("message"))response.message=string(decision["message"]);
            if(decision.contains("interrupt")){require(decision["interrupt"].is_boolean(),"Permission interrupt must be boolean");response.interrupt=decision["interrupt"].flag();}
            if(decision.contains("updatedInput")){require(decision["updatedInput"].is_object(),"Permission updatedInput must be an object");response.updatedArguments=decision["updatedInput"].object();}
            if(decision.contains("updatedPermissions")){require(decision["updatedPermissions"].is_array(),"Permission updatedPermissions must be an array");response.updatedPermissions=decision["updatedPermissions"].array();}
            detail::validatePermissionResponse(response);result.permissionResponse=response;
        }
        if(specific.contains("permissionDecision"))permission(string(specific["permissionDecision"]),specific.contains("permissionDecisionReason")?string(specific["permissionDecisionReason"]):object["reason"].text());
        if(specific.contains("updatedInput")) {require(specific["updatedInput"].is_object(),"Hook updatedInput must be an object");if(!result.block)result.updatedArguments=specific["updatedInput"].object();}
        if(specific.contains("additionalContext")) {const auto value=string(specific["additionalContext"]);if(!result.feedback.empty())result.feedback+='\n';result.feedback+=value;}
        if(specific.contains("initialUserMessage"))result.initialUserMessage=string(specific["initialUserMessage"]);
        if(specific.contains("updatedMCPToolOutput")&&detail::mcpOutputContent(specific["updatedMCPToolOutput"]))
            result.updatedMCPToolOutput=specific["updatedMCPToolOutput"];
    }
    if(object.contains("systemMessage"))result.diagnostics.push_back(ii::json::Object{{"system_message",object["systemMessage"]}});
    return result;
}
}
class CommandHooks::Impl {
public:
    struct Entry {std::string event,matcher,command,condition,status,sha;std::optional<detail::HttpHook> http;std::optional<detail::PromptHook> prompt;agent_text::Pattern regex;bool literal=false,once=false,async=false,rewake=false;int timeout=0,index=0;};
    CommandHookOptions options;
    std::vector<Entry> entries;
    std::counting_semaphore<> permits{0};
    std::mutex mutex;
    std::set<std::string> once;
    struct Process {
        std::string id=iiLocalLLM::detail::requestId();
        CancellationToken token;
        std::shared_ptr<AsyncHookScope> scope;
        std::thread thread;
        std::mutex mutex;
        std::condition_variable changed;
        bool ready=false,finished=false,started=false,background=false;
        std::atomic_bool done=false;
        int asyncTimeout=15000;
        std::ptrdiff_t acknowledgementBytes=0;
        std::string stdoutBytes,stderrBytes;
        detail::ShellExit exit{0,false};
        std::exception_ptr failure;
    };
    std::shared_ptr<AsyncHookScope> defaultScope;
    std::mutex processesMutex;
    std::mutex joining;
    std::vector<std::shared_ptr<Process>> processes;
    bool closed=false;
    Impl(ii::json::Object settings,CommandHookOptions value):options(std::move(value)) {
        require(options.timeoutMs>0&&options.timeoutMs<=3600000&&options.maxHooks>0&&options.maxHooks<=1024
            &&options.maxConcurrentProcesses>0&&options.maxConcurrentProcesses<=32&&options.maxInputBytes>0&&options.maxInputBytes<=4*1024*1024
            &&options.maxOutputBytes>0&&options.maxOutputBytes<=4*1024*1024&&options.maxOnceEntries>0&&options.maxOnceEntries<=1048576
            &&options.maxModelTokens>0&&options.maxModelTokens<=16384,"Invalid command hook limits");
        options.workingDirectory=iiFileProvider::fsio::PathInfo(options.workingDirectory).canonical();
        require(!options.workingDirectory.empty()&&iiFileProvider::fsio::PathInfo(options.workingDirectory).directory(),"Command hook workspace must exist");
        defaultScope=std::make_shared<AsyncHookScope>(std::function<void(const ii::json::Object&)>{},options.maxAsyncRecords);
        permits.release(options.maxConcurrentProcesses);keys(settings,{"hooks","allowedHttpHookUrls","httpHookAllowedEnvVars"});
        detail::validateHttpHookSettings(settings);
        require(settings["hooks"].is_object(),"Command hook settings require a hooks object");
        const std::vector<std::string> events{"PreToolUse","PostToolUse","PostToolUseFailure","Stop","PreCompact","PostCompact","TaskCreated","TaskCompleted","SubagentStart","SubagentStop","BeforeModel","AfterModel","UserPromptSubmit","SessionStart","SessionEnd","PermissionRequest"};
        const auto hooks=settings["hooks"].object();
        for(auto i=hooks.begin();i!=hooks.end();++i) {
            require(std::ranges::contains(events, i->first),"Unsupported command hook event: "+i->first,ErrorCode::RuntimeUnavailable);
            require(i->second.is_array(),"Hook matchers must be an array");
            for(const auto& v:i->second.array()) {
                require(v.is_object(),"Hook matcher must be an object");const auto group=v.object();keys(group,{"matcher","hooks"});
                const auto matcher=group.contains("matcher")?string(group["matcher"],512):std::string();
                const bool literal=agent_text::Pattern("^[a-zA-Z0-9_|]+$").search(matcher).matched();
                agent_text::Pattern regex;if(!literal&&!matcher.empty()&&matcher!="*") {regex=agent_text::Pattern(matcher);require(regex.isValid(),"Invalid hook matcher expression");}
                require(group["hooks"].is_array(),"Matcher hooks must be an array");
                for(const auto& h:group["hooks"].array()) {
                    require(entries.size()<options.maxHooks,"Too many command hooks",ErrorCode::ResourceLimit);
                    require(h.is_object(),"Command hook must be an object");const auto object=h.object();
                    const bool http=object["type"]=="http";
                    const bool prompt=object["type"]=="prompt"||object["type"]=="agent";
                    require(http||prompt||object["type"]=="command","Unsupported hook type",ErrorCode::RuntimeUnavailable);
                    keys(object,prompt?std::vector<std::string>{"type","prompt","model","if","timeout","statusMessage","once"}
                        :http?std::vector<std::string>{"type","url","if","timeout","headers","allowedEnvVars","statusMessage","once"}
                        :std::vector<std::string>{"type","command","if","shell","timeout","statusMessage","once","async","asyncRewake"});
                    for(const auto& flag:{"once","async","asyncRewake"})if(object.contains(flag))require(object[flag].is_boolean(),"Hook flag must be boolean");
                    require(!object.contains("shell")||object["shell"]=="bash","Only POSIX command hook shells are implemented",ErrorCode::RuntimeUnavailable);
#if (!(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)) || TARGET_OS_IPHONE || defined(__ANDROID__) || defined(__EMSCRIPTEN__)
                    if(!http&&!prompt)throw Error(ErrorCode::RuntimeUnavailable,"Command hooks require a desktop host with Bash");
#endif
                    Entry entry;entry.event=i->first;entry.matcher=matcher;entry.literal=literal;entry.regex=regex;
                    entry.async=object["async"].flag();entry.rewake=object["asyncRewake"].flag();
                    if(prompt) {
                        entry.prompt=detail::PromptHook{string(object["prompt"]),{},object["type"]=="agent"};
                        require(!ii::core::trim_ascii(entry.prompt->prompt).empty(),"Empty model hook prompt");
                        if(object.contains("model")){entry.prompt->model=string(object["model"],256);require(!ii::core::trim_ascii(entry.prompt->model).empty(),"Empty hook model");}
                    } else if(http)entry.http=detail::parseHttpHook(object,settings);
                    else {entry.command=string(object["command"]);require(!ii::core::trim_ascii(entry.command).empty(),"Empty hook command");}
                    entry.timeout=prompt?(entry.prompt->agent?60000:30000):options.timeoutMs;entry.once=object["once"].flag();entry.index=entries.size();
                    if(object.contains("timeout")) {const auto seconds=object["timeout"].number(-1);require(seconds>0&&seconds<=3600,"Invalid hook timeout");entry.timeout=std::max(1,int(seconds*1000));}
                    if(object.contains("statusMessage"))entry.status=string(object["statusMessage"],1024);
                    if(object.contains("if")) {entry.condition=string(object["if"],4096);require(parsePermissionRules({entry.condition}).size()==1,"Hook if requires one permission rule");}
                    entry.sha=std::string(iiFileProvider::native::sha256((prompt?entry.prompt->prompt:http?entry.http->url:entry.command)));entries.push_back(std::move(entry));
                }
            }
        }
    }
    ~Impl(){close();}
    void close() {
        std::lock_guard join(joining);
        std::vector<std::shared_ptr<Process>> jobs;
        {std::lock_guard lock(processesMutex);
            for(const auto& job:processes)require(job->thread.get_id()!=std::this_thread::get_id(),"Cannot close command hooks from a completion handler");
            closed=true;jobs=processes;for(const auto& job:jobs)job->token.cancel();}
        for(const auto& job:jobs)if(job->thread.joinable())job->thread.join();
        {std::lock_guard lock(processesMutex);processes.clear();}
    }
    ii::json::Object asyncCompletion(const std::shared_ptr<Process>& job,const Entry& entry,const std::string& event) {
        const auto stdoutText=text(job->stdoutBytes),stderrText=text(job->stderrBytes);
        ii::json::Object result{{"state",job->token.isCancelled()?"cancelled":job->exit.code==0&&!job->exit.crashed?"completed":"failed"},
            {"exit_code",job->exit.code},{"crashed",job->exit.crashed},{"stdout",stdoutText},{"stderr",stderrText},{"wake",false}};
        if(job->failure)std::rethrow_exception(job->failure);
        if(entry.rewake) {
            if(job->exit.code==2&&!job->exit.crashed&&!job->token.isCancelled()) {
                result["wake"]=true;
                result["text"]="Background "+event+" hook reported an error (exit 2):\n"+(stderrText.empty()?stdoutText:stderrText);
            }
            return result;
        }
        // Only context is meaningful after the original action has finished.
        // Late permissions, stop/deny decisions and input/output edits are data.
        ii::json::Object response;bool found=false;
        const auto remaining=ii::core::trim_ascii(job->stdoutBytes.substr(job->acknowledgementBytes));
        const auto whole=ii::json::read_document(remaining).value_or(ii::json::Item{});
        if(whole.is_object()&&!whole.object().contains("async")){response=whole.object();found=true;}
        if(!found)for(const auto& line:ii::core::split_fields(remaining, '\n')) {
            const auto document=ii::json::read_document(ii::core::trim_ascii(line)).value_or(ii::json::Item{});
            if(document.is_object()&&!document.object().contains("async")){response=document.object();break;}
        }
        std::vector<std::string> contexts;
        if(response.contains("systemMessage"))contexts.push_back(string(response["systemMessage"]));
        if(response.contains("hookSpecificOutput")) {
            require(response["hookSpecificOutput"].is_object(),"Async hookSpecificOutput must be an object");
            const auto specific=response["hookSpecificOutput"].object();
            require(specific["hookEventName"]==event,"Async hook output event does not match its invocation");
            if(specific.contains("additionalContext"))contexts.push_back(string(specific["additionalContext"]));
        }
        result["text"]=ii::core::join_fields(contexts, '\n');return result;
    }
    std::shared_ptr<Process> commandProcess(const Entry& entry,const HookInput& input,const std::string& event,const std::string& payload,
        const CancellationToken& token,bool& acquired,bool& started) {
        auto job=std::make_shared<Process>();
        const auto execution=input.modelContext?input.modelContext->executionContext:ToolContext{};
        job->token=CancellationToken::linkedTo(execution.hookCancellation?*execution.hookCancellation:token);
        job->scope=execution.asyncHooks?execution.asyncHooks:defaultScope;
        const bool forceSync=execution.forceSynchronousHooks;
        if(entry.async||entry.rewake)job->asyncTimeout=entry.timeout;
        ii::json::Object identity{{"hook_event_name",event},{"hook_type","command"},{"hook_index",entry.index},{"command_sha256",entry.sha},
            {"session_id",input.sessionId},{"run_id",input.runId},{"tool_name",input.call.name},{"tool_use_id",input.call.id},{"async_rewake",entry.rewake}};
        {
            std::lock_guard lock(processesMutex);require(!closed,"Command hooks are closed",ErrorCode::ShuttingDown);
            for(auto it=processes.begin();it!=processes.end();) {
                if((*it)->done.load()) {if((*it)->thread.joinable())(*it)->thread.join();it=processes.erase(it);}else ++it;
            }
            job->scope->attach(job->id,identity,job->token);
            try {
                processes.push_back(job);
                job->thread=std::thread([this,job,entry,event,payload,forceSync] {
                    const auto begin=std::chrono::steady_clock::now();bool checked=false;
                    auto promote=[&] {
                        if(forceSync||job->background)return;
                        job->scope->background(job->id,job->asyncTimeout);
                        {std::lock_guard lock(job->mutex);job->background=true;job->ready=true;}job->changed.notify_all();
                    };
                    try {
                        auto environment=options.environment;environment.insert_or_assign("CLAUDE_PROJECT_DIR",options.workingDirectory);environment.insert_or_assign("IILOCALLLM_PROJECT_DIR",options.workingDirectory);
                        job->exit=detail::shellProcess(options.workingDirectory,entry.command,entry.timeout,job->token,[&]{job->started=true;},
                            [&](const std::string& bytes,bool error) {
                                require(job->stdoutBytes.size()+job->stderrBytes.size()+bytes.size()<=options.maxOutputBytes,"Command hook output exceeds byte limit",ErrorCode::ResourceLimit);
                                (error?job->stderrBytes:job->stdoutBytes).append(bytes);
                                if(error||checked)return;
                                const auto newline=job->stdoutBytes.find('\n');
                                const auto first=newline==std::string::npos?job->stdoutBytes:job->stdoutBytes.substr(0,newline);
                                const auto document=ii::json::read_document(ii::core::trim_ascii(first)).value_or(ii::json::Item{});
                                if(newline==std::string::npos&&document.missing())return;
                                checked=true;
                                if(!document.is_object()||document.object()["async"]!=true)return;
                                const auto ack=document.object();keys(ack,{"async","asyncTimeout"});
                                if(ack.contains("asyncTimeout"))require(ack["asyncTimeout"].is_number()&&ack["asyncTimeout"].number()>=0&&ack["asyncTimeout"].number()<=3600000,"Invalid async hook timeout metadata");
                                job->acknowledgementBytes=newline==std::string::npos?first.size():newline+1;
                                if(!job->background)job->asyncTimeout=ack["asyncTimeout"].int32(15000)?ack["asyncTimeout"].int32(15000):15000;
                                promote();
                            },payload,&environment,
#ifdef _WIN32
                            {},{},
#else
                            "/bin/sh",{"-c",entry.command},
#endif
                            [&]{if(entry.async||entry.rewake)promote();});
                    }catch(...){job->failure=std::current_exception();}
                    ii::json::Object completion;
                    try {if(job->background)completion=asyncCompletion(job,entry,event);}
                    catch(const Error& error){completion={{"state",error.code()==ErrorCode::Cancelled?"cancelled":"failed"},{"error_code",enumName(error.code())},{"error",std::string(error.what())}};}
                    catch(const std::exception& error){completion={{"state","failed"},{"error",std::string(error.what())}};}
                    catch(...){completion={{"state","failed"},{"error","Unknown async hook failure"}};}
                    completion["duration_ms"]=double(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-begin).count());
                    job->scope->finish(job->id,std::move(completion));permits.release();
                    {std::lock_guard lock(job->mutex);job->finished=true;}job->changed.notify_all();job->done=true;
                });
                acquired=false; // The process worker releases its slot after cleanup/delivery.
            }catch(...) {std::erase(processes, job);job->scope->finish(job->id,{});throw;}
        }
        std::unique_lock lock(job->mutex);
        while(!job->ready&&!job->finished) {
            if(token.isCancelled())job->token.cancel();
            job->changed.wait_for(lock,std::chrono::milliseconds(20));
        }
        started=job->started;
        if(!job->background) {token.throwIfCancelled();if(job->failure)std::rethrow_exception(job->failure);}
        return job;
    }
    bool matches(const Entry& entry,const HookInput& input,const std::string& event) const {
        if(entry.event!=event)return false;
        std::string query=input.call.name;
        if(event=="SubagentStart"||event=="SubagentStop")query=input.context["agent_type"].text();
        if(event=="PreCompact"||event=="PostCompact")query=input.context["trigger"].text();
        if(event=="SessionStart")query=input.context["source"].text();
        if(event=="SessionEnd")query=input.context["reason"].text();
        if(!entry.matcher.empty()&&entry.matcher!="*") {
            if(entry.literal) {if(!std::ranges::contains(ii::core::split_fields(entry.matcher, '|'), query))return false;}
            else if(!entry.regex.search(query).matched())return false;
        }
        if(!entry.condition.empty()) {
            if(input.call.name.empty())return false;
            ToolContext context{input.sessionId,input.runId,options.workingDirectory};
            if(!detail::permissionRulesMatch({{entry.condition,PermissionBehavior::Allow}},ToolDefinition{input.call.name},input.call.arguments,context,false))return false;
        }
        return true;
    }
    // A missing host cannot run a callback. Diagnose it synchronously without
    // waiting for a process permit, including when invoked by a nested hook.
    static bool missingHost(const Entry& entry,const HookInput& input) {
        return entry.prompt && (!input.modelContext || !input.modelContext->model ||
            (entry.prompt->agent && !input.modelContext->agentExecutor));
    }
    HookResult execute(const Entry& entry,const HookInput& input,const std::string& event,const std::string& payload,const CancellationToken& token) {
        bool acquired=false,reserved=false,started=false;const auto key=input.sessionId+'\0'+std::to_string(entry.index);
        const auto begin=std::chrono::steady_clock::now();std::string stdoutBytes,stderrBytes;HookResult result;
        ii::json::Object diagnostic{{"hook_event_name",event},{"hook_index",entry.index},{"hook_type",entry.prompt?(entry.prompt->agent?"agent":"prompt"):entry.http?"http":"command"},
            {entry.prompt?"prompt_sha256":entry.http?"url_sha256":"command_sha256",entry.sha},{"status_message",entry.status}};
        auto release=[&] {if(acquired)permits.release();if(reserved&&!started) {std::lock_guard lock(mutex);once.erase(key);}};
        try {
            if(entry.once) {
                require(!input.sessionId.empty(),"Once hooks require a session identity");std::lock_guard lock(mutex);
                if(once.contains(key))return {};
                require(once.size()<options.maxOnceEntries,"Command hook once table is full",ErrorCode::ResourceLimit);once.insert(key);reserved=true;
            }
            const bool background=(entry.async||entry.rewake)&&(!input.modelContext||!input.modelContext->executionContext.forceSynchronousHooks);
            if(!missingHost(entry,input)) {
                if(background)require(permits.try_acquire(),"Async hook process capacity is full",ErrorCode::QueueFull);
                else while(!permits.try_acquire_for(std::chrono::milliseconds(20)))token.throwIfCancelled();
                acquired=true;
            }
            token.throwIfCancelled();
            if(entry.prompt) {
                const auto outcome=detail::evaluatePromptHook(*entry.prompt,input,payload,options,entry.timeout,token,[&]{started=true;});
                result=outcome.result;diagnostic["model"]=outcome.model;
                diagnostic["history_messages"]=!entry.prompt->agent&&input.modelContext->session?modelMessages(*input.modelContext->session).size():0;
                diagnostic["usage"]=ii::json::Object{{"prompt_tokens",outcome.usage.promptTokens},{"generated_tokens",outcome.usage.generatedTokens},{"cached_tokens",outcome.usage.cachedTokens}};
                for(auto it=outcome.details.begin();it!=outcome.details.end();++it)diagnostic[it->first]=it->second;
                diagnostic["outcome"]=outcome.cancelled?"cancelled":result.block?"blocked":"success";
                if(event=="SessionStart"||event=="SessionEnd"){result.block=false;result.stop=false;result.feedback.clear();result.stopReason.clear();}
            } else if(entry.http) {
                const auto outcome=detail::postHttpHook(*entry.http,payload,options,entry.timeout,token,[&]{started=true;});
                diagnostic["http_status"]=outcome.status;diagnostic["response_bytes"]=outcome.body.size();
                require(outcome.status>=200&&outcome.status<300,"HTTP hook returned a non-success status",ErrorCode::ProtocolError);
                const auto decoded=text(outcome.body);const auto trimmed=ii::core::trim_ascii(decoded);
                const auto document=ii::json::read_document(trimmed.empty()?std::string("{}"):trimmed).value_or(ii::json::Item{});
                require(document.is_object(),"HTTP hook must return a JSON object",ErrorCode::ProtocolError);
                const auto object=document.object();bool suppress=false;
                if(object.contains("async")) {
                    keys(object,{"async","asyncTimeout"});require(object["async"]==true,"Invalid HTTP hook async acknowledgement");
                    require(!object.contains("asyncTimeout")||object["asyncTimeout"].is_number(),"Invalid HTTP hook asyncTimeout");
                    // The endpoint acknowledged asynchronous work. No local
                    // background process, later decision or callback is implied.
                } else result=response(object,event,suppress);
                diagnostic["outcome"]=result.block||(result.permissionResponse&&result.permissionResponse->behavior==PermissionBehavior::Deny)?"blocked":"success";
            } else {
            const auto process=commandProcess(entry,input,event,payload,token,acquired,started);
            if(process->background) {
                diagnostic["outcome"]="backgrounded";diagnostic["hook_id"]=process->id;diagnostic["async_rewake"]=entry.rewake;
                diagnostic["async_timeout_ms"]=process->asyncTimeout;
            } else {
            const auto outcome=process->exit;
            stdoutBytes=process->stdoutBytes.substr(process->acknowledgementBytes);stderrBytes=process->stderrBytes;
            auto stdoutText=text(stdoutBytes),stderrText=text(stderrBytes);bool suppress=false;
            diagnostic["exit_code"]=outcome.code;diagnostic["crashed"]=outcome.crashed;
            const auto trimmed=ii::core::trim_ascii(stdoutBytes);ii::json::Item document;
            if(trimmed.starts_with('{'))document=ii::json::read_document(trimmed).value_or(ii::json::Item{});
            if(event=="PermissionRequest"&&outcome.code==2)result.permissionResponse=PermissionResponse{PermissionBehavior::Deny,stderrText.empty()?std::string("Permission denied by command hook"):stderrText};
            else if(document.is_object()&&(event!="PermissionRequest"||outcome.code==0))result=response(document.object(),event,suppress);
            else if(outcome.code==2&&event!="SessionStart"&&event!="SessionEnd") {result.block=true;result.feedback=stderrText.empty()?std::string("Blocked by command hook"):stderrText;}
            else if(outcome.code==0&&std::set<std::string>{"BeforeModel","PreCompact","UserPromptSubmit","SessionStart"}.contains(event))result.feedback=ii::core::trim_ascii(stdoutText);
            if(outcome.code!=0||outcome.crashed)result.updatedMCPToolOutput.reset();
            diagnostic["outcome"]=result.block||(result.permissionResponse&&result.permissionResponse->behavior==PermissionBehavior::Deny)?"blocked":outcome.code==0?"success":"non_blocking_error";
            if(!suppress)diagnostic["stdout"]=stdoutText.substr(0,4096);diagnostic["stderr"]=stderrText.substr(0,4096);
            }
            }
        } catch(const Error& error) {
            if((error.code()==ErrorCode::Cancelled&&(!entry.prompt||token.isCancelled()))||error.code()==ErrorCode::ConsumerFailure) {release();throw;}
            diagnostic["outcome"]=entry.prompt&&(error.code()==ErrorCode::Timeout||error.code()==ErrorCode::Cancelled)?"cancelled":"non_blocking_error";diagnostic["error_code"]=enumName(error.code());diagnostic["error"]=std::string(error.what());
        } catch(const std::exception& error) {diagnostic["outcome"]="non_blocking_error";diagnostic["error"]=std::string(error.what());}
        release();diagnostic["duration_ms"]=double(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-begin).count());
        result.diagnostics.push_back(diagnostic);return result;
    }
    HookResult invoke(const HookInput& input,const CancellationToken& token) {
        token.throwIfCancelled();const auto event=eventName(input);
        std::vector<Entry> matching;std::map<std::string,std::ptrdiff_t> httpPositions;
        for(const auto& entry:entries)if(matches(entry,input,event)) {
            if(entry.http||entry.prompt) {
                const auto key=(entry.prompt?(entry.prompt->agent?std::string("agent"):std::string("prompt"))+'\0'+entry.prompt->prompt:std::string("http")+'\0'+entry.http->url)+'\0'+entry.condition;
                const auto found=httpPositions.find(key);
                if(found!=httpPositions.cend()){matching[found->second]=entry;continue;}
                httpPositions.emplace(key,matching.size());
            }
            matching.push_back(entry);
        }
        std::erase_if(matching,[&](const Entry& entry){
            if(!entry.once)return false;
            std::lock_guard lock(mutex);return once.contains(input.sessionId+'\0'+std::to_string(entry.index));
        });
        if(matching.empty())return {};
        ii::json::Object body=input.context;body["hook_event_name"]=event;body["session_id"]=input.sessionId;body["run_id"]=input.runId;
        body["cwd"]=options.workingDirectory;
        if(!body.contains("transcript_path"))body["transcript_path"]="";
        if(!body.contains("permission_mode"))body["permission_mode"]="unknown";
        if(!input.call.name.empty()) {body["tool_name"]=input.call.name;body["tool_input"]=input.call.arguments;body["tool_use_id"]=input.call.id;}
        if(input.kind==HookKind::AfterTool) {
            if(input.result.isError) {body["error"]=input.result.text;body["is_interrupt"]=false;}
            else body["tool_response"]=ii::json::Object{{"text",input.result.text},{"data",input.result.data},{"content",input.result.content}};
        }
        if(event=="Stop"||event=="SubagentStop") {body["last_assistant_message"]=input.text;if(!body.contains("stop_hook_active"))body["stop_hook_active"]=false;}
        if(input.kind==HookKind::BeforeModel)body["prompt"]=input.text;
        if(input.kind==HookKind::UserPromptSubmit)body["prompt"]=input.text;
        if(input.kind==HookKind::AfterModel)body["response"]=input.text;
        if(input.kind==HookKind::BeforeCompact)body["custom_instructions"]=input.text;
        if(input.kind==HookKind::AfterCompact)body["compact_summary"]=input.text;
        if(event=="TaskCreated"||event=="TaskCompleted") {
            body["task"]=input.call.arguments;body["task_id"]=input.call.arguments["id"];
            body["task_subject"]=input.call.arguments["subject"];body["task_description"]=input.call.arguments["description"];
        }
        const auto payload=ii::json::serialize(body)+'\n';
        require(payload.size()<=options.maxInputBytes,"Command hook input exceeds byte limit",ErrorCode::ResourceLimit);
        // Resolve unavailable providers first. Use the normal diagnostic/once path
        // so a later host attachment remains eligible. Runnable hooks still race
        // in completion order, including the first complete permission decision.
        HookResult result;
        std::erase_if(matching,[&](const Entry& entry) {
            if(!missingHost(entry,input))return false;
            merge(result,execute(entry,input,event,payload,token),event=="PermissionRequest");
            return true;
        });
        if(matching.empty())return result;
        std::mutex resultMutex;std::exception_ptr failure;ii::runtime::Runtime pool(work::limits(std::min<std::size_t>(options.maxConcurrentProcesses,matching.size()),matching.size()));
        for(const auto& entry:matching)work::submit(pool,[&,entry] {
            try {auto value=execute(entry,input,event,payload,token);std::lock_guard lock(resultMutex);merge(result,value,event=="PermissionRequest");}
            catch(...) {std::lock_guard lock(resultMutex);if(!failure)failure=std::current_exception();}
        });
        work::finish(pool);if(failure)std::rethrow_exception(failure);token.throwIfCancelled();return result;
    }
};
CommandHooks::CommandHooks(ii::json::Object settings,CommandHookOptions options):d(std::make_shared<Impl>(std::move(settings),std::move(options))) {}
Hook CommandHooks::callback() const {return [impl=d](const HookInput& input,const CancellationToken& token){return impl->invoke(input,token);};}
ii::json::Array CommandHooks::asyncResults(const std::string& session,bool consume) const {return consume?d->defaultScope->takeCompleted(session):d->defaultScope->status(session);}
void CommandHooks::close(){d->close();}
ii::json::Object CommandHooks::describe() const {
    bool http=false,command=false,prompt=false,agent=false;for(const auto& e:d->entries){http|=e.http.has_value();prompt|=e.prompt.has_value()&&!e.prompt->agent;agent|=e.prompt.has_value()&&e.prompt->agent;command|=!e.http&&!e.prompt;}
    ii::json::Array entries;for(const auto& e:d->entries)entries.push_back(ii::json::Object{{"event",e.event},{"matcher",e.matcher},{"condition",e.condition},{"once",e.once},
        {"async",e.async||e.rewake},{"async_rewake",e.rewake},
        {"timeout_ms",e.timeout},{"hook_type",e.prompt?(e.prompt->agent?"agent":"prompt"):e.http?"http":"command"},{e.prompt?"prompt_sha256":e.http?"url_sha256":"command_sha256",e.sha},{"status_message",e.status}});
    return {{"provider",int(http)+int(command)+int(prompt)+int(agent)>1?"configured":agent?"agent":prompt?"prompt":http?"http":"command"},{"hooks",entries},
        {"max_concurrent_hooks",d->options.maxConcurrentProcesses},{"max_concurrent_processes",d->options.maxConcurrentProcesses},
        {"max_async_records",d->options.maxAsyncRecords}};
}
}
