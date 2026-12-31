#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "NativeFixture.h"
#include <format>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <FileOperations.h>
#include <vector>
#include <memory>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/CommandHooks.h>
#include <iiMultimodalAgent/agent/McpTools.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iiMultimodalAgent/mcp/HttpClient.h>
#include <iiMultimodalAgent/mcp/HttpServer.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include "../third_party/cpp-httplib/httplib.h"
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace m=iiMultimodalAgent::mcp;
namespace {
const std::string remoteName="mcp__app__observe", original="ORIGINAL_OBSERVATION_83", replacement="교체된 관측 42";
ii::json::Object textBlock(const std::string& value){return {{"type","text"},{"text",value}};}
ii::json::Object schema(){return {{"type","object"},{"properties",ii::json::Object{{"value",ii::json::Object{{"type","string"}}}}},{"required",ii::json::Array{"value"}}};}
m::HttpServerOptions transport() {
    m::HttpServerOptions options;options.authenticate=[](const std::string& token){return token=="test-credential"?std::string("app"):std::string{};};return options;
}
m::HttpOptions connection(const m::HttpServer& server) {
    m::HttpOptions options;options.endpoint=server.endpoint();options.bearerToken=[] {return "test-credential";};return options;
}
struct Remote {
    std::atomic_int calls=0;
    m::HttpServer server;
    std::shared_ptr<m::HttpClient> client;
    std::shared_ptr<a::ToolRegistry> registry=std::make_shared<a::ToolRegistry>();
    Remote():server([this](const std::string&) {
        m::ServerOptions options;
        options.lists["tools/list"]=[](const auto&) {return ii::json::Array{ii::json::Object{{"name","observe"},{"inputSchema",schema()},{"outputSchema",schema()}}};};
        options.handlers["tools/call"]=[this](const ii::json::Object& p,const auto&) {
            ++calls;const auto value=p["arguments"].object()["value"].text();
            return ii::json::Object{{"content",ii::json::Array{textBlock(value)}},{"structuredContent",ii::json::Object{{"value",value=="bad-output"?ii::json::Item(5):ii::json::Item(value)}}},
                {"_meta",ii::json::Object{{"app","fixture"}}},{"isError",value=="tool-error"}};
        };return options;
    },transport()) {
        if(!server.listen())throw std::runtime_error("MCP fixture failed to listen");
        client=std::make_shared<m::HttpClient>(connection(server));
        for(auto tool:a::mcpTools(client,{"app","com.iisacc.fixture"}))registry->add(std::move(tool));
    }
};
ii::json::Object response(const ii::json::Item& value,const std::string& context={}) {
    ii::json::Object specific{{"hookEventName","PostToolUse"},{"updatedMCPToolOutput",value}};
    if(!context.empty())specific["additionalContext"]=context;
    return {{"hookSpecificOutput",specific},{"suppressOutput",true}};
}
ii::json::Object settings(ii::json::Array hooks,const std::string& event="PostToolUse") {
    return {{"hooks",ii::json::Object{{event,ii::json::Array{ii::json::Object{{"hooks",hooks}}}}}}};
}
std::string output(const ii::json::Object& value) {
    // Encode non-ASCII scalars as JSON escapes for byte-exact shell arguments.
    std::string json;
    auto escape=[&](unsigned unit){json+=std::format("\\u{:04x}",unit);};
    for(auto c:agent_text::points(ii::json::serialize(value))){
        if(c<128)json+=char(c);
        else if(c<65536)escape(c);
        else {c-=65536;escape(0xd800+(c>>10));escape(0xdc00+(c&1023));}
    }
    agent_text::substitute(json,"'","'\\''");return "printf '%s\\n' '"+json+"'";
}
ii::json::Object command(const ii::json::Item& value,const std::string& context={}) {return {{"type","command"},{"command",output(response(value,context))}};}
a::CommandHookOptions hookOptions(const std::string& root){a::CommandHookOptions value;value.workingDirectory=root;value.environment={};return value;}
std::shared_ptr<a::RulePolicy> policy(){return std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);}
a::ToolResult run(Remote& remote,const std::string& root,const std::vector<a::Hook>& hooks,const std::string& value=original,const a::EventCallback& event={}) {
    return a::ToolRunner(remote.registry,policy(),{hooks}).run({"call",remoteName,{{"value",value}}},{"s","r",root},event);
}
struct HttpHook {
    httplib::Server server;std::thread thread;int port=0;
    ii::json::Object request;
    explicit HttpHook(ii::json::Object reply) {
        server.Post("/hook",[this,reply](const auto& input,auto& output) {
            request=ii::json::read_document(std::string(input.body)).value_or(ii::json::Item{}).object();
            output.set_content(ii::json::serialize(reply),"application/json");
        });port=server.bind_to_any_port("127.0.0.1");
        if(port<1)throw std::runtime_error("Hook fixture failed to listen");
        thread=std::thread([this]{server.listen_after_bind();});server.wait_until_ready();
    }
    ~HttpHook(){server.stop();if(thread.joinable())thread.join();}
    ii::json::Object hook() const{return {{"type","http"},{"url",std::format("http://127.0.0.1:{}/hook",port)}};}
};
struct Observer final:a::Model {
    a::Message observed;
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken&,const TextCallback&) override {
        if(request.messages.back().role!=a::MessageRole::Tool)return {{},{{"call",remoteName,{{"value",original}}}}};
        observed=request.messages.back();return {observed.text};
    }
};
}
class McpOutputHooksTests final {
public:
    void cppArrayPreservesMcpContentWithoutRetainingOldData() {
        agent_ctest::Workspace root;Remote remote;
        const ii::json::Array content{textBlock(replacement),ii::json::Object{{"type","image"},{"data","AA=="},{"mimeType","image/png"}},
            ii::json::Object{{"type","audio"},{"data","AA=="},{"mimeType","audio/wav"}},
            ii::json::Object{{"type","resource_link"},{"uri","test://selected"},{"name","selected"}},
            ii::json::Object{{"type","resource"},{"resource",ii::json::Object{{"uri","test://note"},{"text","embedded note"}}}}};
        const auto hook=[&](const a::HookInput& input,const auto&) {
            a::HookResult result;if(input.kind==a::HookKind::BeforeTool)result.feedback="pre context";
            if(input.kind==a::HookKind::AfterTool) {result.updatedMCPToolOutput=content;result.feedback="post context";}return result;
        };
        const auto result=run(remote,root.path(),{hook});
        CTEST_CHECK(!result.isError);CTEST_CHECK(result.data.empty());CTEST_COMPARE(result.content,content);CTEST_COMPARE(result.metadata["app"],"fixture");
        CTEST_COMPARE(result.text,replacement+"\nResource: selected (test://selected)\ntest://note\nembedded note\npre context\npost context");
        CTEST_CHECK(remote.registry->get(remoteName).isMcp);CTEST_CHECK(remote.registry->snapshot()->get(remoteName).isMcp);
        CTEST_CHECK(!a::toJson(remote.registry->get(remoteName).definition).contains("isMcp"));
    }
    void cppInvalidReplacementRetainsObservationAndBlockDecision() {
        agent_ctest::Workspace root;Remote remote;
        auto hook=[](const a::HookInput& input,const auto&) {
            a::HookResult result;if(input.kind==a::HookKind::AfterTool) {
                result.updatedMCPToolOutput=ii::json::Object{{"content",ii::json::Array{textBlock("invalid envelope")}}};result.block=true;result.feedback="blocked context";
            }return result;
        };
        ii::json::Array diagnostics;const auto result=run(remote,root.path(),{hook},original,[&](const a::Event& event){if(event.kind==a::EventKind::Hook)diagnostics.push_back(event.data);});
        CTEST_CHECK(result.isError);CTEST_COMPARE(result.data["value"],original);CTEST_CHECK(result.text.ends_with("\nblocked context"));
        CTEST_COMPARE(diagnostics.size(),1);CTEST_COMPARE(diagnostics[0].object()["outcome"],"non_blocking_error");
    }
    void apiRunAndSessionExposeTheReplacedObservation() {
        agent_ctest::Workspace root;Remote remote;HttpHook endpoint(response(replacement));
        a::ApiOptions options{.engine={.decision={.enabled=false}}};options.workingDirectory=root.join("workspace");iiFileProvider::fsio::ensureDirectory(options.workingDirectory);
        options.stateDirectory=root.join("private");const std::string credential(40,'x');options.clientTokens={{"society",credential}};
        a::CommandHooks hooks(settings({endpoint.hook()}),hookOptions(options.workingDirectory));options.engine.hooks={hooks.callback()};
        auto model=std::make_shared<Observer>();a::Api api(model,remote.registry,policy(),options);
        const auto call=[&](const std::string& method,const ii::json::Object& params) {return api.dispatch(method,params,credential).result.get().object();};
        const auto id=call("agent.sessions.create",{{"model","fixture"}}).field("session_id");
        const auto result=call("agent.run",{{"session_id",id},{"prompt","observe"}});CTEST_COMPARE(result["status"],"completed");CTEST_COMPARE(result["text"],replacement);
        bool found=false;for(const auto& value:call("agent.sessions.get",{{"session_id",id}})["messages"].array()) {
            const auto message=value.object();if(message["role"]!="tool")continue;
            found=true;CTEST_COMPARE(message["text"],replacement);CTEST_CHECK(message["data"].object().empty());
            CTEST_COMPARE(message["content"].array(),ii::json::Array{textBlock(replacement)});
        }
        CTEST_CHECK(found);CTEST_COMPARE(remote.calls.load(),1);
    }
    void mcpReexportDropsOnlyTheRewritableOutputSchema() {
        agent_ctest::Workspace root;Remote remote;
        a::Tool native;native.definition=remote.registry->get(remoteName).definition;native.definition.name="native";
        native.execute=[](const auto&,const auto&){return a::ToolResult{original,{{"value",original}}};};remote.registry->add(native);
        for(const bool enabled:{false,true}) {
            a::McpServerOptions bridge;bridge.workingDirectory=root.path();
            if(enabled)bridge.tools.hooks={[](const a::HookInput& input,const auto&) {a::HookResult result;
                if(input.kind==a::HookKind::AfterTool)result.updatedMCPToolOutput=replacement;return result;}};
            const auto protocol=a::mcpServerOptions(remote.registry,policy(),bridge);
            m::HttpServer server([protocol](const auto&){return protocol;},transport());CTEST_CHECK(server.listen());m::HttpClient client(connection(server));
            bool imported=false,local=false;
            for(const auto& value:client.listTools()) {
                const auto definition=value.object();
                if(definition["name"]==remoteName){imported=true;CTEST_COMPARE(definition.contains("outputSchema"),!enabled);}
                if(definition["name"]=="native"){local=true;CTEST_COMPARE(definition["outputSchema"].object(),schema());}
            }
            CTEST_CHECK(imported&&local);
            const auto result=client.callTool(remoteName,{{"value",original}});CTEST_CHECK(!result["isError"].flag());
            if(enabled){CTEST_CHECK(result["structuredContent"].object().empty());CTEST_COMPARE(result["content"].array(),ii::json::Array{textBlock(replacement)});}
            else CTEST_COMPARE(result["structuredContent"].object()["value"],original);
            CTEST_COMPARE(result["_meta"].object()["app"],"fixture");
            CTEST_CHECK(client.callTool(remoteName,{{"value","bad-output"}})["isError"].flag());
            CTEST_COMPARE(client.callTool("native",{{"value",original}})["structuredContent"].object()["value"],original);
        }
    }
    void httpReplacementReachesModelTranscriptAndToolFinished() {
        agent_ctest::Workspace root;Remote remote;HttpHook endpoint(response(replacement));
        a::CommandHooks hooks(settings({endpoint.hook()}),hookOptions(root.path()));
        auto model=std::make_shared<Observer>();a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");options.hooks={hooks.callback()};
        a::Engine engine(model,remote.registry,policy(),options);const auto session=engine.createSession("fixture",root.path());
        a::Event finished;const auto result=engine.run({session.id,"observe"},[&](const a::Event& event){if(event.kind==a::EventKind::ToolFinished)finished=event;}).result.get();
        CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_COMPARE(result.text,replacement);CTEST_COMPARE(remote.calls.load(),1);
        CTEST_COMPARE(model->observed.text,replacement);CTEST_CHECK(model->observed.data.empty());CTEST_COMPARE(model->observed.content,ii::json::Array{textBlock(replacement)});
        CTEST_COMPARE(model->observed.metadata["app"],"fixture");CTEST_COMPARE(finished.text,replacement);CTEST_CHECK(finished.data["result"].object().empty());
        CTEST_COMPARE(finished.data["content"].array(),model->observed.content);
        const auto stored=engine.session(session.id);bool found=false;
        for(const auto& message:stored.messages)if(message.role==a::MessageRole::Tool) {
            found=true;CTEST_COMPARE(message.text,replacement);CTEST_CHECK(message.data.empty());CTEST_COMPARE(message.content,model->observed.content);
            CTEST_CHECK(!ii::json::serialize(a::toJson(message)).contains(original));
        }
        CTEST_CHECK(found);endpoint.server.stop();endpoint.thread.join();
        CTEST_COMPARE(endpoint.request["hook_event_name"],"PostToolUse");
        CTEST_COMPARE(endpoint.request["tool_response"].object()["data"].object()["value"],original);
    }
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
    void wrongEventNonzeroExitAndStopCannotApplyOutput() {
        agent_ctest::Workspace root;Remote remote;
        for(const auto& event:std::vector<std::string>{"PreToolUse","PostToolUseFailure","Stop","PermissionRequest"}) {
            auto value=response(replacement);auto specific=value["hookSpecificOutput"].object();specific["hookEventName"]=event;value["hookSpecificOutput"]=specific;
            a::CommandHooks hooks(settings({ii::json::Object{{"type","command"},{"command",output(value)}}},event),hookOptions(root.path()));
            a::HookInput input{event=="PreToolUse"?a::HookKind::BeforeTool:event=="Stop"?a::HookKind::Stop:event=="PermissionRequest"?a::HookKind::PermissionRequest:a::HookKind::AfterTool,
                "s","r",{"call",remoteName,{}},{},{}};
            input.result.isError=event=="PostToolUseFailure";const auto result=hooks.callback()(input,{});
            CTEST_CHECK(!result.updatedMCPToolOutput);CTEST_COMPARE(result.diagnostics.back().object()["outcome"],"non_blocking_error");
        }
        for(const int code:{1,2}) {
            auto value=command(replacement);value["command"]=value["command"].text()+std::format("; exit {}",code);
            a::CommandHooks hooks(settings({value}),hookOptions(root.path()));const auto result=run(remote,root.path(),{hooks.callback()});
            CTEST_COMPARE(result.data["value"],original);CTEST_CHECK(result.text!=replacement);
        }
        auto stop=response(replacement);stop["continue"]=false;stop["stopReason"]="stop after effect";
        a::CommandHooks hooks(settings({ii::json::Object{{"type","command"},{"command",output(stop)}}}),hookOptions(root.path()));
        const auto before=remote.calls.load();bool finished=false;
        try {run(remote,root.path(),{hooks.callback()},original,[&](const a::Event& event){finished|=event.kind==a::EventKind::ToolFinished;});agent_ctest::fail(__FILE__, __LINE__, "Stop did not propagate");}
        catch(const Error& error){CTEST_COMPARE(error.code(),ErrorCode::Cancelled);}
        CTEST_CHECK(!finished);CTEST_COMPARE(remote.calls.load(),before+1);
    }
    void cancellingAPostHookKeepsTheCompletedExternalEffect() {
        agent_ctest::Workspace root;Remote remote;
        const ii::json::Object value{{"type","command"},{"command","touch hook-started; sleep 30; "+output(response(replacement))}};
        a::CommandHooks hooks(settings({value}),hookOptions(root.path()));CancellationToken token;
        struct Cancel {CancellationToken& token;~Cancel(){token.cancel();}} cancel{token};
        std::atomic_bool finished=false;
        auto pending=std::async(std::launch::async,[&] {
            try {a::ToolContext context{"s","r",root.path()};context.cancellation=token;
                a::ToolRunner(remote.registry,policy(),{{hooks.callback()}}).run({"call",remoteName,{{"value",original}}},context,
                    [&](const a::Event& event){if(event.kind==a::EventKind::ToolFinished)finished=true;});return ErrorCode::None;
            }catch(const Error& error){return error.code();}
        });
        // Cancel before joining even if the fixture's readiness assertion fails.
        const bool started=agent_ctest::waitFor([&]{return agent_ctest::exists(root.join("hook-started"));},5000);token.cancel();
        CTEST_COMPARE(pending.get(),ErrorCode::Cancelled);CTEST_CHECK(started);CTEST_CHECK(!finished.load());CTEST_COMPARE(remote.calls.load(),1);
    }
    void commandReplacementClearsOriginalStructuredOutput() {
        agent_ctest::Workspace root;Remote remote;
        a::CommandHooks hooks(settings({command(replacement)}),hookOptions(root.path()));
        const auto result=run(remote,root.path(),{hooks.callback()});
        CTEST_CHECK(!result.isError);CTEST_COMPARE(result.text,replacement);CTEST_CHECK(result.data.empty());
        CTEST_COMPARE(result.content,ii::json::Array{textBlock(replacement)});CTEST_COMPARE(result.metadata["app"],"fixture");CTEST_COMPARE(remote.calls.load(),1);
    }
    void emptyArraysClearWhileFalseValuesDoNotReplace() {
        agent_ctest::Workspace root;Remote remote;
        for(const ii::json::Item value:{ii::json::Item(nullptr),ii::json::Item(false),ii::json::Item(0),ii::json::Item("")}) {
            a::CommandHooks hooks(settings({command(value)}),hookOptions(root.path()));
            const auto result=run(remote,root.path(),{hooks.callback()});CTEST_COMPARE(result.data["value"],original);CTEST_CHECK(result.text.contains(original));
        }
        a::CommandHooks hooks(settings({command(ii::json::Array{})}),hookOptions(root.path()));
        const auto result=run(remote,root.path(),{hooks.callback()});
        CTEST_CHECK(!result.isError);CTEST_CHECK(result.text.empty());CTEST_CHECK(result.content.empty());CTEST_CHECK(result.data.empty());
    }
    void malformedReplacementCannotEraseAValidEarlierResult() {
        agent_ctest::Workspace root;Remote remote;
        for(const ii::json::Item value:{ii::json::Item(true),ii::json::Item(7),ii::json::Item(ii::json::Object{}),ii::json::Item(ii::json::Array{ii::json::Object{{"type","text"}}}),
            ii::json::Item(ii::json::Array{ii::json::Object{{"type","tool_use"},{"name","Write"}}})}) {
            auto late=command(value);late["command"]="sleep .05; "+late["command"].text();
            a::CommandHooks hooks(settings({late,command(replacement)}),hookOptions(root.path()));
            ii::json::Array diagnostics;const auto result=run(remote,root.path(),{hooks.callback()},original,[&](const a::Event& e){if(e.kind==a::EventKind::Hook)diagnostics.push_back(e.data);});
            CTEST_CHECK(!result.isError);CTEST_COMPARE(result.text,replacement);CTEST_CHECK(result.data.empty());
            bool invalid=false;for(const auto& d:diagnostics)invalid|=d.object()["outcome"]=="non_blocking_error";CTEST_CHECK(invalid);
        }
    }
    void callbacksObserveReplacementAndKeepAdditionalContext() {
        agent_ctest::Workspace root;Remote remote;auto slow=command("last","second context");slow["command"]="sleep .05; "+slow["command"].text();
        a::CommandHooks first(settings({slow,command("first","first context")}),hookOptions(root.path()));
        a::CommandHooks second(settings({command(replacement,"third context")}),hookOptions(root.path()));
        a::ToolResult seen;
        auto observer=[&](const a::HookInput& input,const auto&){if(input.kind==a::HookKind::AfterTool)seen=input.result;return a::HookResult{};};
        const auto result=run(remote,root.path(),{first.callback(),observer,second.callback()});
        CTEST_CHECK(seen.text.starts_with("last\n"));CTEST_CHECK(seen.data.empty());CTEST_COMPARE(seen.content,ii::json::Array{textBlock("last")});
        CTEST_COMPARE(result.text,replacement+"\nfirst context\nsecond context\nthird context");CTEST_CHECK(!result.isError);
    }
    void nativeMetadataSpoofsErrorsAndDeniedCallsRetainTheirResults() {
        agent_ctest::Workspace root;Remote remote;
        auto native=remote.registry->get(remoteName);native.definition.name="mcp__spoof__observe";
        // Copy the public definition, not the trusted imported Tool identity.
        a::Tool spoof;spoof.definition=native.definition;spoof.execute=[](const auto&,const auto&){return a::ToolResult{original,{{"value",original}}};};remote.registry->add(spoof);
        a::CommandHooks hooks(settings({command(replacement)}),hookOptions(root.path()));
        const auto nativeResult=a::ToolRunner(remote.registry,policy(),{{hooks.callback()}}).run({"call",spoof.definition.name,{{"value",original}}},{"s","r",root.path()});
        CTEST_COMPARE(nativeResult.text,original);CTEST_COMPARE(nativeResult.data["value"],original);
        for(const auto& value:std::vector<std::string>{"tool-error","bad-output"}) {const auto result=run(remote,root.path(),{hooks.callback()},value);CTEST_CHECK(result.isError);CTEST_CHECK(result.text!=replacement);}
        const auto before=remote.calls.load();
        a::ToolRunner denied(remote.registry,std::make_shared<a::RulePolicy>(a::PermissionMode::DontAsk),{{hooks.callback()}});
        CTEST_CHECK(denied.run({"call",remoteName,{{"value",original}}},{"s","r",root.path()}).isError);CTEST_COMPARE(remote.calls.load(),before);
    }
#endif
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    McpOutputHooksTests tests;
    runner.run("cppArrayPreservesMcpContentWithoutRetainingOldData", [&] { tests.cppArrayPreservesMcpContentWithoutRetainingOldData(); });
    runner.run("cppInvalidReplacementRetainsObservationAndBlockDecision", [&] { tests.cppInvalidReplacementRetainsObservationAndBlockDecision(); });
    runner.run("apiRunAndSessionExposeTheReplacedObservation", [&] { tests.apiRunAndSessionExposeTheReplacedObservation(); });
    runner.run("mcpReexportDropsOnlyTheRewritableOutputSchema", [&] { tests.mcpReexportDropsOnlyTheRewritableOutputSchema(); });
    runner.run("httpReplacementReachesModelTranscriptAndToolFinished", [&] { tests.httpReplacementReachesModelTranscriptAndToolFinished(); });
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
    runner.run("wrongEventNonzeroExitAndStopCannotApplyOutput", [&] { tests.wrongEventNonzeroExitAndStopCannotApplyOutput(); });
    runner.run("cancellingAPostHookKeepsTheCompletedExternalEffect", [&] { tests.cancellingAPostHookKeepsTheCompletedExternalEffect(); });
    runner.run("commandReplacementClearsOriginalStructuredOutput", [&] { tests.commandReplacementClearsOriginalStructuredOutput(); });
    runner.run("emptyArraysClearWhileFalseValuesDoNotReplace", [&] { tests.emptyArraysClearWhileFalseValuesDoNotReplace(); });
    runner.run("malformedReplacementCannotEraseAValidEarlierResult", [&] { tests.malformedReplacementCannotEraseAValidEarlierResult(); });
    runner.run("callbacksObserveReplacementAndKeepAdditionalContext", [&] { tests.callbacksObserveReplacementAndKeepAdditionalContext(); });
    runner.run("nativeMetadataSpoofsErrorsAndDeniedCallsRetainTheirResults", [&] { tests.nativeMetadataSpoofsErrorsAndDeniedCallsRetainTheirResults(); });
#endif
    return runner.result();
}
