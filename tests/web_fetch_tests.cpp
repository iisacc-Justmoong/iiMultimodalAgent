#include "NativeFixture.h"
#include <format>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/WebFetch.h>
#include <iiMultimodalAgent/agent/Tools.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include "../third_party/cpp-httplib/httplib.h"
#include <atomic>
#include <mutex>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
struct Endpoint {
    httplib::Server server; std::thread thread; int port;
    std::atomic<int> calls=0;std::mutex mutex;
    std::function<void(const httplib::Request&,httplib::Response&)> handler;
    Endpoint() {
        server.Get(".*",[this](const auto& req,auto& res){++calls;std::lock_guard lock(mutex);
            if(handler)handler(req,res);else res.set_content("<h1>문서</h1><p>내용 &amp; facts</p>","text/html; charset=utf-8");});
        port=server.bind_to_any_port("127.0.0.1");if(port<1)throw std::runtime_error("Cannot bind web fixture");
        thread=std::thread([this]{server.listen_after_bind();});server.wait_until_ready();
    }
    ~Endpoint(){server.stop();thread.join();}
    std::string origin()const{return std::format("http://127.0.0.1:{}",port);}
    std::string url(std::string path="/page")const{return origin()+path;}
    void set(std::function<void(const httplib::Request&,httplib::Response&)> f){std::lock_guard lock(mutex);handler=std::move(f);}
};
class Model final:public a::Model {
public:
    a::ModelRequest request;std::atomic<int> calls=0;bool bad=false,slow=false;int budget=0;std::string pageUrl;
    a::ModelReply generate(const a::ModelRequest& r,const CancellationToken& t,const std::function<bool(const std::string&)>&)override {
        if(!r.systemPromptOnly&&!pageUrl.empty()) {
            if(r.messages.back().role==a::MessageRole::Tool)return {"ANSWER "+r.messages.back().text,{},{10,5}};
            return {{},{{"fetch","WebFetch",{{"url",pageUrl},{"prompt","Read facts"}}}},{20,9}};
        }
        request=r;++calls;while(slow&&!t.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));t.throwIfCancelled();
        if(bad)return {{},{{"forbidden","Bash",{{"command","touch bad"}}}}};
        const auto p=ii::json::read_document(r.messages.back().text).value_or(ii::json::Item{}).object();
        return {p["prompt"].text()+"\n"+p["content"].text(),{},Usage{40,7,4}};
    }
    std::optional<ContextBudget> measure(const a::ModelRequest& r,const CancellationToken&)override {if(!budget)return std::nullopt;return ContextBudget{std::int64_t(r.messages.back().text.size()),budget};}
};
class IsoFallbackModel final:public a::Model {
public:
    std::string origin; bool sawSkill = false;
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken& token,const TextCallback&) override {
        token.throwIfCancelled();
        if (request.systemPromptOnly) {
            const auto page=ii::json::read_document(request.messages.back().text).value_or(ii::json::Item{}).object();
            return {page["content"].text(),{}};
        }
        for(const auto& message:request.messages)
            if(message.text.contains("Find installation media")&&message.text.contains("Debian arm64"))sawSkill=true;
        const auto& last=request.messages.back();
        if(last.role!=a::MessageRole::Tool)
            return {{},{{"search","WebFetch",{{"url",origin+"/search?q=Debian%20arm64%20ISO"},{"prompt","Find the official result"}}}}};
        if(last.isError)return {"Search failed: "+last.text,{}};
        if(last.toolCallId=="search")
            return {{},{{"official","WebFetch",{{"url",origin+"/official"},{"prompt","Check the ISO and checksums"}}}}};
        return {last.text,{}};
    }
};
a::WebFetchOptions options(const Endpoint& e){a::WebFetchOptions o;o.privateOrigins={e.origin()};o.model="fixture";return o;}
a::ToolContext context(std::string id="owner"){a::ToolContext c;c.sessionId=id;return c;}
ii::json::Object args(const std::string& url,std::string prompt="Extract facts"){return {{"url",url},{"prompt",prompt}};}
}
class WebFetchTests {
public:
    void builtinIsoSkillCanUseWebFetchFallback() {
        Endpoint e;agent_ctest::Workspace root;
        const auto work=root.join("work");iiFileProvider::fsio::ensureDirectory(work);
        e.set([](const auto& req,auto& res){
            if(req.path=="/search")res.set_content("<a href='/official'>Publisher installation page</a>","text/html");
            else if(req.path=="/official")res.set_content("<a href='/debian-arm64.iso'>Debian arm64 ISO</a><a href='/SHA256SUMS'>SHA-256 list</a>","text/html");
            else res.status=404;
        });
        auto model=std::make_shared<IsoFallbackModel>();model->origin=e.origin();
        auto registry=std::make_shared<a::ToolRegistry>();
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Default,std::vector<a::PermissionRule>{{"WebFetch(domain:127.0.0.1)",a::PermissionBehavior::Allow}});
        a::EngineOptions o{.decision={.enabled=false}};o.sessionsDirectory=root.join("sessions");
        o.webFetchEnabled=true;o.webFetch=options(e);o.webFetch.deferred=false;
        o.projectContext.enabled=false;o.compaction.automatic=false;o.toolSearch.enabled=false;
        a::Engine engine(model,registry,policy,o);const auto id=engine.createSession("fixture",work).id;
        a::RunRequest request{id};request.skill="find-iso";request.skillArguments="Debian arm64";
        const auto result=engine.run(request).result.get();
        CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_CHECK(model->sawSkill);
        CTEST_COMPARE(e.calls.load(),2);CTEST_CHECK(result.text.contains("debian-arm64.iso"));
        CTEST_CHECK(result.text.contains("SHA256SUMS"));
    }
    void htmlIsParsedAndSummarizerHasNoAmbientHistoryOrTools() {
        Endpoint e;e.set([](const auto& req,auto& res){
            if(req.has_header("Cookie")||req.has_header("Authorization"))throw std::runtime_error("Leaked credentials");
            res.set_content("<title>Hidden title</title><script>STEAL</script><style>HIDDEN</style><h2>제목 &amp; 자료</h2>"
                "<p>WEB_TEST_42 Hello <strong>bold</strong> <em>word</em><a href='/next?q=1&amp;x=2'>Link</a><img alt='Diagram' src='/pic.png'>"
                "<ul><li>첫째<li>둘째</ul><pre><code>if (a &lt; b) {\n  x++;\n}</code></pre>"
                "<table><tr><th>A<th>B<tr><td>one<td>two</table>","text/html; charset=utf-8");});
        auto model=std::make_shared<Model>();a::WebFetch fetch(model,options(e));auto c=context();
        auto parent=std::make_shared<a::Session>();parent->model="parent";parent->systemPrompt="PRIVATE_SYSTEM";
        parent->messages.push_back({{},a::MessageRole::User,"PRIVATE_MESSAGE"});c.sessionSnapshot=parent;
        auto result=fetch.fetch(args(e.url()),c);CTEST_CHECK(!result.isError);const auto text=result.data["result"].text();
        CTEST_CHECK(text.contains("WEB_TEST_42"));CTEST_CHECK(text.contains("## 제목 & 자료"));CTEST_CHECK(text.contains("**bold**"));CTEST_CHECK(text.contains("*word*"));
        CTEST_CHECK(text.contains("[Link]("+e.origin()+"/next?q=1&x=2)"));CTEST_CHECK(text.contains("Diagram"));
        CTEST_CHECK(text.contains("- 첫째"));CTEST_CHECK(text.contains("if (a < b)"));CTEST_CHECK(text.contains("one"));
        CTEST_CHECK(!text.contains("STEAL")&&!text.contains("HIDDEN"));CTEST_CHECK(model->request.tools.empty());
        CTEST_COMPARE(model->request.messages.size(),1);CTEST_CHECK(!model->request.messages.front().text.contains("PRIVATE_"));
        CTEST_CHECK(model->request.systemPromptOnly);CTEST_COMPARE(model->request.toolChoice,"none");
        CTEST_COMPARE(model->request.enableThinking,std::optional<bool>(false));CTEST_COMPARE(result.data["usage"].object()["generated_tokens"].int32(),7);
    }
    void cacheStoresContentAndIsBoundedByOwnerTtlAndBytes() {
        Endpoint e;auto model=std::make_shared<Model>();auto o=options(e);o.cacheTtlMs=40;o.maxCacheEntries=1;
        a::WebFetch fetch(model,o);auto c=context();
        CTEST_CHECK(!fetch.fetch(args(e.url(),"FIRST"),c).data["cached"].flag());
        auto second=fetch.fetch(args(e.url(),"SECOND"),c);CTEST_CHECK(second.data["cached"].flag());
        CTEST_CHECK(second.text.contains("SECOND"));CTEST_COMPARE(e.calls.load(),1);CTEST_COMPARE(model->calls.load(),2);
        fetch.fetch(args(e.url()),context("other"));CTEST_COMPARE(e.calls.load(),2);
        fetch.fetch(args(e.url()),c);CTEST_COMPARE(e.calls.load(),3);
        std::this_thread::sleep_for(std::chrono::milliseconds(55));fetch.fetch(args(e.url()),c);CTEST_COMPARE(e.calls.load(),4);
        fetch.clearCache();fetch.fetch(args(e.url()),c);CTEST_COMPARE(e.calls.load(),5);
        o.maxCacheBytes=1;a::WebFetch tiny(model,o);tiny.fetch(args(e.url()),c);tiny.fetch(args(e.url()),c);CTEST_COMPARE(e.calls.load(),7);
    }
    void redirectsDoNotGrantANewOriginOrRetryErrors() {
        Endpoint e,other;auto model=std::make_shared<Model>();auto o=options(e);o.privateOrigins.push_back(other.origin());o.maxRedirects=2;
        e.set([&](const auto& req,auto& res){if(req.path=="/same")res.set_redirect("/page",303);
            else if(req.path=="/cross")res.set_redirect(other.url(),302);
            else if(req.path=="/loop")res.set_redirect("/loop",307);
            else if(req.path=="/bad"){res.status=503;res.set_content("broken","text/plain");}
            else res.set_content("FINAL","text/plain");});
        a::WebFetch fetch(model,o);auto c=context();
        auto same=fetch.fetch(args(e.url("/same")),c);CTEST_CHECK(same.text.contains("FINAL"));CTEST_COMPARE(same.data["final_url"].text(),e.url());
        auto cross=fetch.fetch(args(e.url("/cross")),c);CTEST_COMPARE(cross.data["redirect_url"].text(),other.url());
        CTEST_COMPARE(other.calls.load(),0);CTEST_COMPARE(model->calls.load(),1);
        CTEST_THROWS(Error,fetch.fetch(args(e.url("/loop")),c));
        const auto before=e.calls.load();for(int i=0;i<2;++i)CTEST_THROWS(Error,fetch.fetch(args(e.url("/bad")),c));CTEST_COMPARE(e.calls.load(),before+2);
    }
    void urlsPrivateNetworksAndExactDomainRulesAreCheckedBeforeIo() {
        Endpoint e;auto model=std::make_shared<Model>();a::WebFetchOptions o;o.model="fixture";a::WebFetch fetch(model,o);
        for(const std::string& url:std::vector<std::string>{e.url(),"file:///etc/passwd","https://user:pw@example.com","https://[::1]/","https://169.254.169.254/","https://192.168.1.1/","https://localhost/"})
            CTEST_THROWS(Error,fetch.fetch(args(url),context()));
        CTEST_COMPARE(e.calls.load(),0);CTEST_COMPARE(model->calls.load(),0);
        for(const auto& host:std::vector<std::string>{"[::ffff:127.0.0.1]","[2002:7f00:1::]","[2001::1]","[2001:db8::1]","224.0.0.1","100.64.0.1","0.0.0.0"}) {
            try{fetch.fetch(args("https://"+host+"/"),context());agent_ctest::fail(__FILE__, __LINE__, "Reserved address accepted");}catch(const Error& error){CTEST_COMPARE(error.code(),ErrorCode::Unauthorized);}
        }
        a::WebFetch allowed(model,options(e));auto registry=std::make_shared<a::ToolRegistry>();registry->add(allowed.tool());
        auto input=args(e.url());auto definition=allowed.tool().definition;
        CTEST_COMPARE(a::RulePolicy().decide(definition,input,context()).behavior,a::PermissionBehavior::Ask);
        a::RulePolicy rule(a::PermissionMode::Default,{{"WebFetch(domain:127.0.0.1)",a::PermissionBehavior::Allow}});
        CTEST_COMPARE(rule.decide(definition,input,context()).behavior,a::PermissionBehavior::Allow);
        CTEST_COMPARE(rule.decide(definition,args("https://127.0.0.1.example.org/"),context()).behavior,a::PermissionBehavior::Ask);
        a::ToolRunner denied(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass,std::vector<a::PermissionRule>{{"WebFetch(domain:127.0.0.1)",a::PermissionBehavior::Deny}}));
        CTEST_CHECK(denied.run({"call","WebFetch",input},context()).isError);CTEST_COMPARE(e.calls.load(),0);
        a::ToolRunner yes(registry,std::make_shared<a::RulePolicy>(rule));CTEST_CHECK(!yes.run({"call","WebFetch",input},context()).isError);
        CTEST_THROWS(Error,registry->validateInput("WebFetch",{{"url",e.url()},{"prompt","x"},{"headers",ii::json::Object{}}}));
    }
    void bytesTimeoutCancellationAndModelFailuresAreBounded() {
        Endpoint e;auto model=std::make_shared<Model>();auto o=options(e);o.maxContentBytes=1024;o.timeoutMs=50;
        e.set([](const auto& req,auto& res){if(req.path=="/slow")std::this_thread::sleep_for(std::chrono::milliseconds(150));res.set_content(std::string(2048,'a'),"text/plain");});
        a::WebFetch fetch(model,o);CTEST_THROWS(Error,fetch.fetch(args(e.url()),context()));
        CTEST_THROWS(Error,fetch.fetch(args(e.url("/slow")),context()));
        auto c=context();c.cancellation.cancel();CTEST_THROWS(Error,fetch.fetch(args(e.url()),c));CTEST_COMPARE(model->calls.load(),0);
        e.set([](const auto&,auto& res){res.set_content("fine","text/plain");});o.timeoutMs=2000;model->bad=true;a::WebFetch invalid(model,o);
        CTEST_THROWS(Error,invalid.fetch(args(e.url()),context()));
        model->bad=false;model->slow=true;o.summaryTimeoutMs=25;a::WebFetch slow(model,o);
        CTEST_THROWS(Error,slow.fetch(args(e.url()),context()));
    }
    void binaryFilesAreOwnedArtifactsAndNeverDecodedAsPageText() {
        Endpoint e;e.set([](const auto&,auto& res){res.set_content(std::string("%PDF-1.7\0BINARY",15),"application/pdf");});
        auto model=std::make_shared<Model>();a::WebFetch fetch(model,options(e));agent_ctest::Workspace root;
        auto c=context();c.artifactsDirectory=root.join("owner");auto r=fetch.fetch(args(e.url()),c);
        const auto path=r.data["artifact"].object()["path"].text();CTEST_CHECK(path.starts_with(c.artifactsDirectory+'/'));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);CTEST_CHECK(agent_files::openRead(file,filePathForIO));CTEST_COMPARE(agent_files::read(file,file.size()),std::string("%PDF-1.7\0BINARY",15));CTEST_COMPARE(model->calls.load(),0);
        CTEST_THROWS(Error,fetch.fetch(args(e.url()),context()));
    }
    void encodingTruncationAndNativeContextBudgetAreHonored() {
        Endpoint e;e.set([](const auto&,auto& res){res.set_content(std::string("caf\xe9 \x80",6),"text/plain; charset=windows-1252");});
        auto model=std::make_shared<Model>();auto o=options(e);a::WebFetch fetch(model,o);
        CTEST_CHECK(fetch.fetch(args(e.url()),context()).text.contains("café €"));
        e.set([](const auto&,auto& res){res.set_content((std::string(3000,'x')+std::string("😀")),"text/plain");});
        model->budget=1500;a::WebFetch bounded(model,o);auto r=bounded.fetch(args(e.url()),context());
        CTEST_CHECK(r.data["truncated"].flag());CTEST_CHECK(model->request.messages.back().text.size()+model->request.generation.maxTokens+64<=1500);
        model->budget=0;o.maxMarkdownCharacters=3001;a::WebFetch unicode(model,o);r=unicode.fetch(args(e.url()),context());
        const auto content=ii::json::read_document(model->request.messages.back().text).value_or(ii::json::Item{}).object()["content"].text();
        CTEST_COMPARE(content.size(),3000);CTEST_CHECK(r.data["truncated"].flag());
        o.maxOutputBytes=10;a::WebFetch output(model,o);CTEST_THROWS(Error,output.fetch(args(e.url()),context()));
    }
    void htmlResourceLimitsCancellationAndConcurrentAdmission() {
        Endpoint e;auto model=std::make_shared<Model>();auto o=options(e);o.maxConcurrentFetches=1;a::WebFetch fetch(model,o);
        e.set([](const auto&,auto& res){res.set_content(agent_ctest::repeat(std::string("<p>x</p>"),70000),"text/html");});
        CTEST_THROWS(Error,fetch.fetch(args(e.url("/large-tree")),context()));CTEST_COMPARE(model->calls.load(),0);
        e.set([](const auto&,auto& res){res.set_content((agent_ctest::repeat(std::string("<div>"),300)+"x"+agent_ctest::repeat(std::string("</div>"),300)),"text/html");});
        CTEST_THROWS(Error,fetch.fetch(args(e.url("/deep-tree")),context()));CTEST_COMPARE(model->calls.load(),0);
        e.set([](const auto&,auto& res){res.set_content("<meta charset=windows-1252><p>caf\xe9</p>","text/html");});
        CTEST_CHECK(fetch.fetch(args(e.url("/meta")),context()).text.contains("café"));
        e.set([](const auto&,auto& res){res.set_content("SAFE","text/plain");});model->slow=true;auto c=context();
        auto running=std::async(std::launch::async,[&]{return fetch.fetch(args(e.url()),c);});CTEST_WAIT_COMPARE_TIMEOUT(model->calls.load(),2,3000);
        CTEST_THROWS(Error,fetch.fetch(args(e.url()),context("other")));c.cancellation.cancel();CTEST_THROWS(Error,running.get());
        model->slow=false;CTEST_CHECK(!fetch.fetch(args(e.url()),context()).isError);
    }
    void engineOffersNativeToolAndKeepsExtractionUsageSeparate() {
        Endpoint e;agent_ctest::Workspace root;const auto work=root.join("work");iiFileProvider::fsio::ensureDirectory(work);
        auto model=std::make_shared<Model>();model->pageUrl=e.url();auto registry=std::make_shared<a::ToolRegistry>();
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Default,std::vector<a::PermissionRule>{{"WebFetch(domain:127.0.0.1)",a::PermissionBehavior::Allow}});
        a::EngineOptions o{.decision={.enabled=false}};o.sessionsDirectory=root.join("sessions");o.webFetchEnabled=true;o.webFetch=options(e);o.webFetch.deferred=false;
        o.skills.enabled=false;o.projectContext.enabled=false;o.compaction.automatic=false;o.toolSearch.enabled=false;
        a::Engine engine(model,registry,policy,o);auto id=engine.createSession("fixture",work).id;
        const auto result=engine.run({id,"Read the web page"}).result.get();CTEST_COMPARE(result.status,a::RunStatus::Completed);
        CTEST_CHECK(result.text.contains("내용 & facts"));CTEST_COMPARE(result.usage.generatedTokens,14);CTEST_COMPARE(engine.session(id).messages.size(),4);
        CTEST_COMPARE(engine.session(id).messages[2].data["usage"].object()["generated_tokens"].int32(),7);
        model->slow=true;auto future=std::async(std::launch::async,[&]{return engine.runWebFetch(id,args(e.url()));});
        CTEST_WAIT_COMPARE_TIMEOUT(model->calls.load(),2,3000);engine.endSession(id);CTEST_THROWS(Error,future.get());
        o.sessionsDirectory=root.join("disabled");o.webFetchEnabled=false;a::Engine disabled(model,registry,policy,o);CTEST_CHECK(!disabled.webFetchTool());
    }
    void authenticatedApiAndMcpBindTheSessionAndExposeCapability() {
        Endpoint e;agent_ctest::Workspace root;const auto work=root.join("work");iiFileProvider::fsio::ensureDirectory(work);
        auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Default,std::vector<a::PermissionRule>{{"WebFetch(domain:127.0.0.1)",a::PermissionBehavior::Allow}});
        a::EngineOptions o{.decision={.enabled=false}};o.webFetchEnabled=true;o.webFetch=options(e);o.webFetch.model.clear();o.skills.enabled=false;o.projectContext.enabled=false;
        a::ApiOptions apiOptions{.engine={.decision={.enabled=false}}};apiOptions.workingDirectory=work;apiOptions.stateDirectory=root.join("api");apiOptions.engine=o;
        apiOptions.clientTokens={{"society",std::string(48,'a')},{"dreamscapes",std::string(48,'b')}};a::Api api(model,registry,policy,apiOptions);
        auto call=[&](std::string method,ii::json::Object params={},std::string token=std::string(48,'a')){return api.dispatch(method,params,token).result.get().object();};
        CTEST_CHECK(call("agent.info")["web_fetch_enabled"].flag());const auto id=call("agent.sessions.create",{{"model","fixture"}})["session_id"].text();
        auto params=args(e.url());params["session_id"]=id;const auto result=call("agent.web.fetch",params);CTEST_CHECK_MESSAGE(!result["is_error"].flag(),(result["text"].text()).c_str());
        CTEST_COMPARE(model->request.model,"fixture");CTEST_COMPARE(call("agent.sessions.get",{{"session_id",id}})["message_count"].int32(),0);
        CTEST_THROWS(Error,call("agent.web.fetch",params,std::string(48,'b')));const auto count=e.calls.load();
        params["privateOrigins"]=ii::json::Array{e.origin()};CTEST_CHECK(call("agent.web.fetch",params)["is_error"].flag());CTEST_COMPARE(e.calls.load(),count);
        a::Tool mark;mark.definition.name="Mark";mark.definition.inputSchema={{"type","object"},{"additionalProperties",false}};
        mark.execute=[](const ii::json::Object&,const a::ToolContext&){return a::ToolResult{"MARKED",{{"marked",true}}};};registry->add(mark);
        policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Default,std::vector<a::PermissionRule>{{"WebFetch(domain:127.0.0.1)",a::PermissionBehavior::Allow},{"Mark",a::PermissionBehavior::Allow}});
        o.sessionsDirectory=root.join("mcp");auto engine=std::make_shared<a::Engine>(model,registry,policy,o);
        a::McpServerOptions mo;mo.engine=engine;mo.model="fixture";mo.workingDirectory=work;
        iiMultimodalAgent::mcp::ServerSession server(a::mcpServerOptions(registry,policy,mo));
        auto rpc=[&](int id,std::string method,ii::json::Object params){server.receive(ii::json::Object{{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",params}});
            for(int i=0;i<400;++i)for(const auto& v:server.takeMessages(10))if(v.object()["id"]==id)return v.object();throw std::runtime_error("MCP timed out");};
        const auto init=rpc(1,"initialize",{{"protocolVersion","2025-11-25"},{"capabilities",ii::json::Object{}},{"clientInfo",ii::json::Object{{"name","test"},{"version","1"}}}});
        CTEST_CHECK(ii::json::serialize(init).contains("iisacc/webFetch"));server.receive(ii::json::Object{{"jsonrpc","2.0"},{"method","notifications/initialized"}});
        const auto reply=rpc(2,"tools/call",{{"name","WebFetch"},{"arguments",args(e.url())}})["result"].object();
        CTEST_CHECK_MESSAGE(!reply["isError"].flag()&&reply.contains("structuredContent"),ii::json::serialize(reply).data());
        CTEST_COMPARE(reply["structuredContent"].object()["code"].int32(),200);CTEST_COMPARE(model->request.model,"fixture");
        model->slow=true;
        server.receive(ii::json::Object{{"jsonrpc","2.0"},{"id",3},{"method","tools/call"},{"params",ii::json::Object{{"name","WebFetch"},{"arguments",args(e.url())}}}});
        CTEST_WAIT_COMPARE_TIMEOUT(model->calls.load(),3,3000);
        server.receive(ii::json::Object{{"jsonrpc","2.0"},{"id",4},{"method","tools/call"},{"params",ii::json::Object{{"name","Mark"},{"arguments",ii::json::Object{}}}}});
        bool marked=false;for(int i=0;i<25&&!marked;++i)for(const auto& v:server.takeMessages(10))if(v.object()["id"]==4)marked=true;
        server.receive(ii::json::Object{{"jsonrpc","2.0"},{"method","notifications/cancelled"},{"params",ii::json::Object{{"requestId",3}}}});
        CTEST_CHECK_MESSAGE(marked,"WebFetch held the application execution lock while waiting for its own model");
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    WebFetchTests tests;
    runner.run("builtinIsoSkillCanUseWebFetchFallback", [&] { tests.builtinIsoSkillCanUseWebFetchFallback(); });
    runner.run("htmlIsParsedAndSummarizerHasNoAmbientHistoryOrTools", [&] { tests.htmlIsParsedAndSummarizerHasNoAmbientHistoryOrTools(); });
    runner.run("cacheStoresContentAndIsBoundedByOwnerTtlAndBytes", [&] { tests.cacheStoresContentAndIsBoundedByOwnerTtlAndBytes(); });
    runner.run("redirectsDoNotGrantANewOriginOrRetryErrors", [&] { tests.redirectsDoNotGrantANewOriginOrRetryErrors(); });
    runner.run("urlsPrivateNetworksAndExactDomainRulesAreCheckedBeforeIo", [&] { tests.urlsPrivateNetworksAndExactDomainRulesAreCheckedBeforeIo(); });
    runner.run("bytesTimeoutCancellationAndModelFailuresAreBounded", [&] { tests.bytesTimeoutCancellationAndModelFailuresAreBounded(); });
    runner.run("binaryFilesAreOwnedArtifactsAndNeverDecodedAsPageText", [&] { tests.binaryFilesAreOwnedArtifactsAndNeverDecodedAsPageText(); });
    runner.run("encodingTruncationAndNativeContextBudgetAreHonored", [&] { tests.encodingTruncationAndNativeContextBudgetAreHonored(); });
    runner.run("htmlResourceLimitsCancellationAndConcurrentAdmission", [&] { tests.htmlResourceLimitsCancellationAndConcurrentAdmission(); });
    runner.run("engineOffersNativeToolAndKeepsExtractionUsageSeparate", [&] { tests.engineOffersNativeToolAndKeepsExtractionUsageSeparate(); });
    runner.run("authenticatedApiAndMcpBindTheSessionAndExposeCapability", [&] { tests.authenticatedApiAndMcpBindTheSessionAndExposeCapability(); });
    return runner.result();
}
