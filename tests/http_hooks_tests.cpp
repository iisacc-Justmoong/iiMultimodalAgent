#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "NativeFixture.h"
#include <format>
#include <iiSDKCore/Process/Process.h>
#include <iiFileProviderNativeDevice.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <AgentText.h>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/CommandHooks.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include "../third_party/cpp-httplib/httplib.h"
#include <future>
#include <mutex>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
struct Endpoint {
    httplib::Server server;
    std::thread thread;
    int port=0;
    std::atomic_int calls=0;
    std::mutex mutex;
    ii::json::Object received;
    std::string auth,filtered,host;
    std::function<void(const httplib::Request&,httplib::Response&)> handler;
    void setHandler(std::function<void(const httplib::Request&,httplib::Response&)> value){std::lock_guard lock(mutex);handler=std::move(value);}
    Endpoint() {
        server.Post(".*",[this](const auto& request,auto& response) {
            ++calls;
            std::function<void(const httplib::Request&,httplib::Response&)> callback;
            {std::lock_guard lock(mutex);
                received=ii::json::read_document(std::string(request.body)).value_or(ii::json::Item{}).object();
                auth=std::string(request.get_header_value("Authorization"));
                filtered=std::string(request.get_header_value("X-Filtered"));
                host=std::string(request.get_header_value("Host"));
                callback=handler;
            }
            if(callback)callback(request,response);else response.set_content("{}","application/json");
        });
        port=server.bind_to_any_port("127.0.0.1");
        if(port<1)throw std::runtime_error("Cannot bind hook fixture");
        thread=std::thread([this]{server.listen_after_bind();});server.wait_until_ready();
    }
    ~Endpoint(){server.stop();if(thread.joinable())thread.join();}
    std::string url(const std::string& path="/hook") const{return std::format("http://127.0.0.1:{}",port)+path;}
};
ii::json::Object settings(const std::string& event,ii::json::Object hook) {
    return {{"hooks",ii::json::Object{{event,ii::json::Array{ii::json::Object{{"matcher","Write|Edit"},{"hooks",ii::json::Array{hook}}}}}}}};
}
ii::json::Object hook(const std::string& url){return {{"type","http"},{"url",url}};}
a::HookInput input(){return {a::HookKind::BeforeTool,"session","run",{"call","Write",{{"path","original.txt"},{"content","$(touch INJECTED) 한글"}}},{},{}};}
ii::json::Object pre(const std::string& decision,const ii::json::Object& update={}) {
    ii::json::Object value{{"hookEventName","PreToolUse"},{"permissionDecision",decision}};
    if(!update.empty())value["updatedInput"]=update;
    return {{"hookSpecificOutput",value}};
}
ii::json::Object diagnostic(const a::HookResult& result){return result.diagnostics.back().object();}
}
class HttpHooksTests final {
public:
    void httpPostsOriginalJsonAndOnlyInterpolatesAllowedHeaders() {
        agent_ctest::Workspace work;Endpoint endpoint;a::CommandHookOptions options;options.workingDirectory=work.path();
        options.environment=ii::process::Environment{};
        options.environment.insert_or_assign("HOOK_TOKEN","fixture\r\n token");options.environment.insert_or_assign("FORBIDDEN","SHOULD_NOT_LEAK");
        auto value=hook(endpoint.url());value["allowedEnvVars"]=ii::json::Array{"HOOK_TOKEN"};
        value["headers"]=ii::json::Object{{"Authorization","Bearer ${HOOK_TOKEN}"},{"X-Filtered","$FORBIDDEN/${HOOK_TOKEN}"}};
        try {
            a::CommandHooks hooks(settings("PreToolUse",value),options);
            const auto result=hooks.callback()(input(),{});CTEST_COMPARE(diagnostic(result)["outcome"],"success");
            CTEST_COMPARE(endpoint.calls.load(),1);
            {std::lock_guard lock(endpoint.mutex);
                CTEST_COMPARE(endpoint.received["tool_input"],input().call.arguments);
                CTEST_COMPARE(endpoint.received["hook_event_name"],"PreToolUse");CTEST_COMPARE(endpoint.received["cwd"],work.path());
                CTEST_COMPARE(endpoint.auth,"Bearer fixture token");CTEST_COMPARE(endpoint.filtered,"/fixture token");
            }
            const auto described=ii::json::serialize(hooks.describe());
            CTEST_CHECK(!described.contains("HOOK_TOKEN")&&!described.contains("127.0.0.1")&&!described.contains("fixture token"));
        } catch(const Error& error){agent_ctest::fail(__FILE__, __LINE__, error.what());}
    }
    void successfulHttpDecisionsReachTheRealToolAndRecheckHostDeny() {
        agent_ctest::Workspace work;Endpoint endpoint;a::CommandHookOptions options;options.workingDirectory=work.path();options.environment={};
        endpoint.setHandler([](const auto&,auto& reply){reply.set_content(ii::json::serialize(pre("allow",{{"path","approved.txt"},{"content","APPROVED"}})),"application/json");});
        try {
            a::CommandHooks hooks(settings("PreToolUse",hook(endpoint.url())),options);
            auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work.path());
            a::ToolRunner runner(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::DontAsk),{{hooks.callback()}});
            const auto result=runner.run(input().call,{"session","run",work.path()});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
            iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(work.join("approved.txt"));CTEST_CHECK(agent_files::openRead(file,filePathForIO));CTEST_COMPARE(agent_files::read(file,file.size()),"APPROVED");
            CTEST_CHECK(!agent_ctest::exists(work.join("original.txt")));
            a::ToolRunner denied(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::DontAsk,std::vector<a::PermissionRule>{{"Write",a::PermissionBehavior::Deny}}),{{hooks.callback()}});
            CTEST_CHECK(denied.run(input().call,{"session","run",work.path()}).isError);
        } catch(const Error& error){agent_ctest::fail(__FILE__, __LINE__, error.what());}
    }
    void httpStatusAndMalformedBodiesCannotGrantOrInjectPlainText() {
        agent_ctest::Workspace work;Endpoint endpoint;a::CommandHookOptions options;options.workingDirectory=work.path();options.environment={};options.maxOutputBytes=1024;
        struct Case{int status;std::string body;bool success;};
        const std::vector<Case> cases{{200,"",true},{204,"",true},{200,"{}",true},{200,"{\"async\":true,\"asyncTimeout\":1000}",true},{200,"{\"async\":false}",false},{200,"NOT_JSON",false},{200,"[]",false},
            {200,"{broken",false},{200,"{\"value\":\"\xff\"}",false},{200,std::string(2048,'x'),false},
            {500,ii::json::serialize(pre("allow")),false},{302,ii::json::serialize(pre("allow")),false}};
        for(const auto& test:cases) {
            endpoint.setHandler([&](const auto&,auto& reply){reply.status=test.status;reply.set_header("Location",endpoint.url("/redirected"));reply.set_content(test.body,"application/json");});
            try {
                const auto before=endpoint.calls.load();
                const auto result=a::CommandHooks(settings("PreToolUse",hook(endpoint.url())),options).callback()(input(),{});
                CTEST_COMPARE(endpoint.calls.load(),before+1);CTEST_CHECK(!result.permission&&!result.permissionResponse&&!result.block&&!result.stop);CTEST_CHECK(result.feedback.empty());
                CTEST_COMPARE(diagnostic(result)["outcome"],test.success?"success":"non_blocking_error");
            } catch(const Error& error){agent_ctest::fail(__FILE__, __LINE__, error.what());}
        }
    }
    void urlAndEnvironmentPoliciesAreAppliedBeforeAnyRequest() {
        agent_ctest::Workspace work;Endpoint endpoint;a::CommandHookOptions options;options.workingDirectory=work.path();options.environment={};
        options.environment.insert_or_assign("A","KEPT");options.environment.insert_or_assign("B","OMITTED");
        auto value=hook(endpoint.url());value["allowedEnvVars"]=ii::json::Array{"A","B"};value["headers"]=ii::json::Object{{"Authorization","$A/$B"}};
        auto config=settings("PreToolUse",value);config["allowedHttpHookUrls"]=ii::json::Array{};
        try {
            const auto rejected=a::CommandHooks(config,options).callback()(input(),{});CTEST_COMPARE(endpoint.calls.load(),0);
            CTEST_COMPARE(diagnostic(rejected)["outcome"],"non_blocking_error");
            config["allowedHttpHookUrls"]=ii::json::Array{endpoint.url("/*")};config["httpHookAllowedEnvVars"]=ii::json::Array{"A"};
            const auto result=a::CommandHooks(config,options).callback()(input(),{});CTEST_COMPARE(diagnostic(result)["outcome"],"success");
            CTEST_COMPARE(endpoint.calls.load(),1);
            {std::lock_guard lock(endpoint.mutex);CTEST_COMPARE(endpoint.auth,"KEPT/");}
            options.environment.insert_or_assign("A",std::string("INVALID")+char(0x7f));
            const auto invalid=a::CommandHooks(config,options).callback()(input(),{});
            CTEST_COMPARE(diagnostic(invalid)["outcome"],"non_blocking_error");CTEST_COMPARE(endpoint.calls.load(),1);
        } catch(const Error& error){agent_ctest::fail(__FILE__, __LINE__, error.what());}
    }
    void privateAndMappedAddressesAreRejectedAndLoopbackDnsWorks() {
        agent_ctest::Workspace work;Endpoint endpoint;a::CommandHookOptions options;options.workingDirectory=work.path();options.environment={};options.timeoutMs=200;
        for(const std::string& address:{"0.0.0.1","10.0.0.1","100.64.0.1","100.100.100.200","169.254.169.254","172.16.0.1","172.31.1.1","192.168.1.1",
                "[::]","[fc00::1]","[fd00::1]","[fe80::1]","[febf::1]","[::ffff:192.168.1.1]","[::ffff:a9fe:a9fe]"}) {
            const auto result=a::CommandHooks(settings("PreToolUse",hook("http://"+address+"/hook")),options).callback()(input(),{});
            CTEST_COMPARE(diagnostic(result)["error_code"],"unauthorized");CTEST_COMPARE(endpoint.calls.load(),0);
        }
        auto url=endpoint.url();agent_text::substitute(url,"127.0.0.1","localhost");
        const auto result=a::CommandHooks(settings("PreToolUse",hook(url)),options).callback()(input(),{});
        CTEST_COMPARE(diagnostic(result)["outcome"],"success");CTEST_COMPARE(endpoint.calls.load(),1);
        std::lock_guard lock(endpoint.mutex);CTEST_COMPARE(endpoint.host,std::format("localhost:{}",endpoint.port));
    }
    void timeoutAndCancellationReleaseCapacityAndOnceIsShared() {
        agent_ctest::Workspace work;Endpoint endpoint;a::CommandHookOptions options;options.workingDirectory=work.path();options.environment={};options.maxConcurrentProcesses=1;
        endpoint.setHandler([](const auto&,auto& reply){std::this_thread::sleep_for(250ms);reply.set_content("{}","application/json");});
        auto value=hook(endpoint.url());value["timeout"]=0.04;
        auto timed=a::CommandHooks(settings("PreToolUse",value),options).callback()(input(),{});
        CTEST_COMPARE(diagnostic(timed)["error_code"],"timeout");
        value["timeout"]=2;value["once"]=true;a::CommandHooks hooks(settings("PreToolUse",value),options);CancellationToken token;
        const auto before=endpoint.calls.load();auto pending=std::async(std::launch::async,[&]{return hooks.callback()(input(),token);});
        CTEST_WAIT_DEFAULT(endpoint.calls.load()>before);token.cancel();
        CTEST_CHECK(pending.wait_for(500ms)==std::future_status::ready);
        try{(void)pending.get();agent_ctest::fail(__FILE__, __LINE__, "Cancelled HTTP hook completed");}catch(const Error& error){CTEST_COMPARE(error.code(),ErrorCode::Cancelled);}
        CTEST_CHECK(hooks.callback()(input(),{}).diagnostics.empty());
        endpoint.setHandler({});
        auto other=input();other.sessionId="second";const auto completed=hooks.callback()(other,{});CTEST_COMPARE(diagnostic(completed)["outcome"],"success");
        const auto count=endpoint.calls.load();std::vector<std::future<a::HookResult>> calls;
        other.sessionId="race";for(int n=0;n<8;++n)calls.push_back(std::async(std::launch::async,[&]{return hooks.callback()(other,{});}));
        for(auto& call:calls)(void)call.get();CTEST_COMPARE(endpoint.calls.load(),count+1);
    }
    void httpPermissionRequestKeepsItsDecisionWhenACommandFinishesLater() {
        agent_ctest::Workspace work;Endpoint endpoint;a::CommandHookOptions options;options.workingDirectory=work.path();options.environment={};
        const ii::json::Object decision{{"behavior","allow"},{"updatedInput",ii::json::Object{{"path","approved.txt"},{"content","APPROVED"}}}};
        endpoint.setHandler([&](const auto&,auto& reply){reply.set_content(ii::json::serialize(ii::json::Object{{"hookSpecificOutput",ii::json::Object{{"hookEventName","PermissionRequest"},{"decision",decision}}}}),"application/json");});
        auto config=settings("PermissionRequest",hook(endpoint.url()));auto groups=config["hooks"].object();auto group=groups["PermissionRequest"].array()[0].object();
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
        auto entries=group["hooks"].array();entries.push_back(ii::json::Object{{"type","command"},{"command","sleep .15; printf '{\"hookSpecificOutput\":{\"hookEventName\":\"PermissionRequest\",\"decision\":{\"behavior\":\"deny\",\"interrupt\":true}}}'"}});
        group["hooks"]=entries;groups["PermissionRequest"]=ii::json::Array{group};config["hooks"]=groups;
#endif
        auto request=input();request.kind=a::HookKind::PermissionRequest;
        const auto result=a::CommandHooks(config,options).callback()(request,{});CTEST_CHECK(result.permissionResponse);
        CTEST_COMPARE(result.permissionResponse->behavior,a::PermissionBehavior::Allow);CTEST_CHECK(!result.stop&&!result.permissionResponse->interrupt);
        CTEST_COMPARE(result.permissionResponse->updatedArguments->field("content"),"APPROVED");
    }
    void unsupportedAndInvalidConfigurationIsRejected() {
        agent_ctest::Workspace work;a::CommandHookOptions options;options.workingDirectory=work.path();options.environment={};
        for(const ii::json::Object& value:{hook("file:///tmp/value"),hook("http://user:secret@127.0.0.1/"),hook("http://127.0.0.1/#fragment"),
                ii::json::Object{{"type","http"},{"url","http://127.0.0.1/"},{"headers",ii::json::Object{{"Host","spoof"}}}},
                ii::json::Object{{"type","http"},{"url","http://127.0.0.1/"},{"allowedEnvVars",true}},
                ii::json::Object{{"type","http"},{"url","http://127.0.0.1/"},{"async",true}}}) {
            try{a::CommandHooks ignored(settings("PreToolUse",value),options);agent_ctest::fail(__FILE__, __LINE__, "Invalid HTTP hook accepted");}catch(const Error&){}
        }
    }
    void environmentProxyAndNoProxyUseHostOwnedRouting() {
        agent_ctest::Workspace work;Endpoint proxy;a::CommandHookOptions options;options.workingDirectory=work.path();options.environment={};
        options.environment.insert_or_assign("HTTPS_PROXY",proxy.url("/"));
        auto config=settings("PreToolUse",hook("http://10.0.0.2/hook"));
        const auto routed=a::CommandHooks(config,options).callback()(input(),{});
        CTEST_COMPARE(diagnostic(routed)["outcome"],"success");CTEST_COMPARE(proxy.calls.load(),1);
        {std::lock_guard lock(proxy.mutex);CTEST_COMPARE(proxy.host,"10.0.0.2");}
        options.environment.insert_or_assign("NO_PROXY","10.0.0.2");
        const auto direct=a::CommandHooks(config,options).callback()(input(),{});
        CTEST_COMPARE(diagnostic(direct)["error_code"],"unauthorized");CTEST_COMPARE(proxy.calls.load(),1);
        options.environment.erase("NO_PROXY");options.httpProxy=ii::network::HttpProxy{.type=ii::network::ProxyType::disabled};
        const auto disabled=a::CommandHooks(config,options).callback()(input(),{});
        CTEST_COMPARE(diagnostic(disabled)["error_code"],"unauthorized");CTEST_COMPARE(proxy.calls.load(),1);
    }
    void duplicateHttpUrlsUseLastMatchedConfigurationButKeepDistinctConditions() {
        agent_ctest::Workspace work;Endpoint endpoint;a::CommandHookOptions options;options.workingDirectory=work.path();options.environment={};
        auto first=hook(endpoint.url()),last=first;
        first["headers"]=ii::json::Object{{"Authorization","FIRST"}};last["headers"]=ii::json::Object{{"Authorization","LAST"}};
        const auto config=[&](ii::json::Array values){return ii::json::Object{{"hooks",ii::json::Object{{"PreToolUse",ii::json::Array{
            ii::json::Object{{"matcher","Write"},{"hooks",values}},
            ii::json::Object{{"matcher","Read"},{"hooks",ii::json::Array{first}}}}}}}};};
        const auto deduplicated=a::CommandHooks(config({first,last}),options).callback()(input(),{});
        CTEST_COMPARE(endpoint.calls.load(),1);CTEST_COMPARE(deduplicated.diagnostics.size(),1);
        {std::lock_guard lock(endpoint.mutex);CTEST_COMPARE(endpoint.auth,"LAST");}
        first["if"]="Write";last["if"]="Write(original.txt)";
        const auto distinct=a::CommandHooks(config({first,last}),options).callback()(input(),{});
        CTEST_COMPARE(endpoint.calls.load(),3);CTEST_COMPARE(distinct.diagnostics.size(),2);
    }
    void invalidHeaderNamesAreRejectedBeforeNetworkIo() {
        agent_ctest::Workspace work;Endpoint endpoint;a::CommandHookOptions options;options.workingDirectory=work.path();options.environment={};
        for(const std::string& name:{"X-Policy\n","X-Policy\r\n","X Policy","X-Policy:"}) {
            auto value=hook(endpoint.url());value["headers"]=ii::json::Object{{name,"VALUE"}};
            bool rejected=false;try{a::CommandHooks ignored(settings("PreToolUse",value),options);}catch(const Error&){rejected=true;}
            CTEST_CHECK_MESSAGE(rejected,("Accepted header name: "+name).c_str());
        }
        CTEST_COMPARE(endpoint.calls.load(),0);
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    HttpHooksTests tests;
    runner.run("httpPostsOriginalJsonAndOnlyInterpolatesAllowedHeaders", [&] { tests.httpPostsOriginalJsonAndOnlyInterpolatesAllowedHeaders(); });
    runner.run("successfulHttpDecisionsReachTheRealToolAndRecheckHostDeny", [&] { tests.successfulHttpDecisionsReachTheRealToolAndRecheckHostDeny(); });
    runner.run("httpStatusAndMalformedBodiesCannotGrantOrInjectPlainText", [&] { tests.httpStatusAndMalformedBodiesCannotGrantOrInjectPlainText(); });
    runner.run("urlAndEnvironmentPoliciesAreAppliedBeforeAnyRequest", [&] { tests.urlAndEnvironmentPoliciesAreAppliedBeforeAnyRequest(); });
    runner.run("privateAndMappedAddressesAreRejectedAndLoopbackDnsWorks", [&] { tests.privateAndMappedAddressesAreRejectedAndLoopbackDnsWorks(); });
    runner.run("timeoutAndCancellationReleaseCapacityAndOnceIsShared", [&] { tests.timeoutAndCancellationReleaseCapacityAndOnceIsShared(); });
    runner.run("httpPermissionRequestKeepsItsDecisionWhenACommandFinishesLater", [&] { tests.httpPermissionRequestKeepsItsDecisionWhenACommandFinishesLater(); });
    runner.run("unsupportedAndInvalidConfigurationIsRejected", [&] { tests.unsupportedAndInvalidConfigurationIsRejected(); });
    runner.run("environmentProxyAndNoProxyUseHostOwnedRouting", [&] { tests.environmentProxyAndNoProxyUseHostOwnedRouting(); });
    runner.run("duplicateHttpUrlsUseLastMatchedConfigurationButKeepDistinctConditions", [&] { tests.duplicateHttpUrlsUseLastMatchedConfigurationButKeepDistinctConditions(); });
    runner.run("invalidHeaderNamesAreRejectedBeforeNetworkIo", [&] { tests.invalidHeaderNamesAreRejectedBeforeNetworkIo(); });
    return runner.result();
}
