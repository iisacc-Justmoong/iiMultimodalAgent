#include "ChildFixture.h"
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <AgentFiles.h>
#include "native_link.h"
#include <iiMultimodalAgent/agent/Lsp.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <future>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
struct Fixture {
    agent_ctest::Workspace root;
    a::ToolContext context; a::LspOptions options;
    Fixture(std::string mode={}){context.sessionId="owner";context.workingDirectory=root.path();if(agent_ctest::run("git",{"init","-q",root.path()}).code!=0)throw std::runtime_error("git init failed");
        a::LspServerOptions server;server.name="fixture";server.command=LSP_FIXTURE;server.arguments={mode,root.join("messages.jsonl")};server.extensions={{".cpp","cpp"}};
        server.settings={{"fixture",ii::json::Object{{"enabled",true}}}};options.servers={server};write("main.cpp","int main() { return 0; }\n");}
    void write(const std::string& path,const std::string& bytes){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(root.join(path));if(!agent_files::openWrite(file,filePathForIO)||agent_files::write(file,bytes)!=bytes.size())throw std::runtime_error("fixture write failed");}
    ii::json::Object args(std::string operation="hover",std::string path="main.cpp")const{return {{"operation",operation},{"filePath",path},{"line",1},{"character",5}};}
    ii::json::Array messages(){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(root.join("messages.jsonl"));if(!agent_files::openRead(file,filePathForIO))return {};ii::json::Array result;for(const auto& line:ii::core::split_fields(agent_files::read(file,file.size()), '\n'))if(!line.empty())result.push_back(ii::json::read_document(line).value_or(ii::json::Item{}).object());return result;}
};
}
class LspTests {
public:
 void nativeOperationsUsePersistentServerAndPreserveProtocolData(){Fixture f;a::Lsp lsp(f.options);auto definition=lsp.tool().definition;CTEST_CHECK(definition.readOnly&&definition.deferred&&definition.concurrencySafe);
    for(const auto& op:{"goToDefinition","findReferences","hover","documentSymbol","workspaceSymbol","goToImplementation","prepareCallHierarchy","incomingCalls","outgoingCalls"}) {
        const auto r=lsp.query(f.args(op),f.context);CTEST_CHECK_MESSAGE(!r.isError,(r.text).c_str());CTEST_COMPARE(r.data["operation"].text(),std::string(op));CTEST_CHECK(r.data.contains("data"));
        CTEST_CHECK(!r.text.contains("outside/secret"));CTEST_COMPARE(r.data["resultCount"].int32(),1);}
    const auto result=lsp.query(f.args(),f.context);CTEST_CHECK(result.text.contains("한글 opened=1 changed=0"));
    CTEST_COMPARE(result.data["data"].object()["observed_position"].object()["character"].int32(),4);
    auto status=lsp.status(f.context);CTEST_COMPARE(status["servers"].array().size(),1);CTEST_COMPARE(status["diagnostics"].array().size(),1);
    lsp.closeSession("owner");CTEST_COMPARE(lsp.status(f.context)["servers"].array().size(),0);
    bool shutdown=false,exit=false,settings=false;for(const auto& m:f.messages()){auto o=m.object();shutdown|=o["method"]=="shutdown";exit|=o["method"]=="exit";settings|=o["id"]=="server-settings"&&o["result"].array().front().object()["enabled"].flag();}
    CTEST_CHECK(shutdown&&exit&&settings);
 }
 void changedFilesSendVersionedUtf16FullRangeReplacement(){Fixture f;f.write("main.cpp",std::string("// 🌐\nint value;\n"));a::Lsp lsp(f.options);CTEST_THROWS(Error,lsp.query(f.args(),f.context));auto valid=f.args();valid["character"]=1;lsp.query(valid,f.context);
    f.write("main.cpp","int updated;\n");auto r=lsp.query(f.args(),f.context);CTEST_CHECK(r.text.contains("changed=1 version=2"));
    auto change=r.data["data"].object()["last_change"].object()["contentChanges"].array().front().object();
    CTEST_COMPARE(change["range"].object()["end"].object()["line"].int32(),2);CTEST_COMPARE(change["text"].text(),"int updated;\n");
    lsp.query(f.args(),f.context);CTEST_COMPARE(lsp.status(f.context)["servers"].array().size(),1);
 }
 void scopePermissionsAndOwnerIsolation(){Fixture f;auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Default,std::vector<a::PermissionRule>{{"Read(secret.cpp)",a::PermissionBehavior::Deny}});a::Lsp lsp(f.options,policy);
    f.write("secret.cpp","int secret;\n");auto registry=std::make_shared<a::ToolRegistry>();registry->add(lsp.tool());a::ToolRunner runner(registry,policy);
    CTEST_CHECK(runner.run({"denied","LSP",f.args("hover","secret.cpp")},f.context).isError);CTEST_CHECK(f.messages().empty());
    CTEST_THROWS(Error,lsp.query(f.args("hover","../outside.cpp"),f.context));
    auto context=f.context;context.protectedPaths={f.root.join("main.cpp")};CTEST_THROWS(Error,lsp.query(f.args(),context));
    lsp.query(f.args(),f.context);auto other=f.context;other.sessionId="second";lsp.query(f.args(),other);
    auto s1=lsp.status(f.context)["servers"].array().front().object();auto s2=lsp.status(other)["servers"].array().front().object();CTEST_CHECK(s1["pid"]!=s2["pid"]);
 }
 void cancellationTimeoutAndProtocolErrorsReleaseProcesses(){Fixture f("slow");f.options.requestTimeoutMs=150;a::Lsp lsp(f.options);auto timer=std::chrono::steady_clock::now();timer=std::chrono::steady_clock::now();CTEST_THROWS(Error,lsp.query(f.args(),f.context));CTEST_CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-timer).count()<2000);
    auto c=f.context;auto pending=std::async(std::launch::async,[&]{try{lsp.query(f.args(),c);return false;}catch(const Error& e){return e.code()==ErrorCode::Cancelled;}});std::this_thread::sleep_for(std::chrono::milliseconds(30));c.cancellation.cancel();CTEST_CHECK(pending.get());
    for(const auto& mode:{"bad-frame","utf8","unsupported","crash","invalid-result"}){Fixture bad(mode);a::Lsp invalid(bad.options);CTEST_THROWS(Error,invalid.query(bad.args(),bad.context));}
 }
 void schemaAndBoundsRejectBeforeStartingServer(){Fixture f;a::Lsp lsp(f.options);auto r=std::make_shared<a::ToolRegistry>();r->add(lsp.tool());
    auto args=f.args();args["command"]="evil";CTEST_THROWS(Error,r->validateInput("LSP",args));
    args=f.args();args["line"]=0;CTEST_THROWS(Error,lsp.query(args,f.context));
    args=f.args();args["character"]=1000;CTEST_THROWS(Error,lsp.query(args,f.context));
    f.write("main.cpp",std::string("a\0b",3));CTEST_THROWS(Error,lsp.query(f.args(),f.context));CTEST_CHECK(f.messages().empty());
    auto options=f.options;options.maxDocumentBytes=5;a::Lsp small(options);f.write("main.cpp","int main();\n");CTEST_THROWS(Error,small.query(f.args(),f.context));
    options=f.options;options.maxInstances=1;a::Lsp bounded(options);bounded.query(f.args(),f.context);auto other=f.context;other.sessionId="other";CTEST_THROWS(Error,bounded.query(f.args(),other));
 }
 void transientContentModifiedRetriesWithinTheSameBudget(){Fixture f("retry");f.options.requestTimeoutMs=4000;a::Lsp lsp(f.options);CTEST_CHECK(lsp.query(f.args(),f.context).text.contains("한글"));}
 void hostPolicyReceivesTheSameNativeDefinitionDuringRevalidation(){
    class Policy:public a::PermissionPolicy {public:a::PermissionDecision decide(const a::ToolDefinition& tool,const ii::json::Object& args,const a::ToolContext& context)const override {
        if(tool.name=="LSP"&&(tool.deferred||tool.metadata["source"]!="builtin.lsp"||tool.metadata["canonical_path"].text().empty()||!tool.inputSchema["properties"].object().contains("operation")))return {a::PermissionBehavior::Deny,"Missing native LSP identity or canonical path"};
        return a::RulePolicy().decide(tool,args,context);}};
    Fixture f;auto policy=std::make_shared<Policy>();a::Lsp lsp(f.options,policy);auto registry=std::make_shared<a::ToolRegistry>();registry->add(lsp.tool(false));
    const auto result=a::ToolRunner(registry,policy).run({"native","LSP",f.args()},f.context);CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
 }
 void preparedPathCannotBeRedirectedAfterPermissionPreview(){Fixture f;f.write("secret.cpp","int private_value;\n");CTEST_CHECK(createNativeTestLink(f.root.join("main.cpp"),f.root.join("alias.cpp")));
    a::Lsp lsp(f.options);const auto prepared=lsp.tool().prepare(f.args("hover","alias.cpp"),f.context);
    CTEST_COMPARE(prepared.definition.metadata["canonical_path"].text(),f.root.join("main.cpp"));CTEST_CHECK(agent_ctest::remove(f.root.join("alias.cpp")));CTEST_CHECK(createNativeTestLink(f.root.join("secret.cpp"),f.root.join("alias.cpp")));
    CTEST_THROWS(Error,prepared.execute());CTEST_CHECK(f.messages().empty());
 }
 void initializationErrorsArePublicErrors(){Fixture f("init-error");a::Lsp lsp(f.options);CTEST_THROWS(Error,lsp.query(f.args(),f.context));}
 void ignoredLocationsAndHostConfigAreValidated(){Fixture f;a::Lsp lsp(f.options);f.write(".gitignore","main.cpp\n");auto result=lsp.query(f.args("goToDefinition"),f.context);CTEST_COMPARE(result.data["resultCount"].int32(),0);CTEST_CHECK(result.data["filtered_results"].int32()>=2);
    const ii::json::Object server{{"command",LSP_FIXTURE},{"args",ii::json::Array{"",f.root.join("json.log")}},{"extensionToLanguage",ii::json::Object{{".cpp","cpp"}}}};
    auto config=ii::json::Object{{"servers",ii::json::Object{{"fixture",server}}}};CTEST_COMPARE(a::lspOptionsFromJson(config).servers.size(),1);
    config["command"]="bad";CTEST_THROWS(Error,a::lspOptionsFromJson(config));config.erase("command");config["request_timeout_ms"]=1.5;CTEST_THROWS(Error,a::lspOptionsFromJson(config));
 }
 void queuedCancellationDoesNotWaitForActiveAnalysis(){Fixture f("slow");f.options.requestTimeoutMs=3000;a::Lsp lsp(f.options);auto first=f.context;
    auto active=std::async(std::launch::async,[&]{try{lsp.query(f.args(),first);}catch(const Error&){};});
    for(int i=0;i<100;++i){if(ii::json::serialize(f.messages()).contains("textDocument/hover"))break;std::this_thread::sleep_for(std::chrono::milliseconds(10));}
    auto second=f.context;auto queued=std::async(std::launch::async,[&]{try{lsp.query(f.args(),second);return false;}catch(const Error& e){return e.code()==ErrorCode::Cancelled;}});
    std::this_thread::sleep_for(std::chrono::milliseconds(30));auto time=std::chrono::steady_clock::now();time=std::chrono::steady_clock::now();second.cancellation.cancel();const auto cancelled=queued.get();first.cancellation.cancel();active.get();CTEST_CHECK(cancelled);CTEST_CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-time).count()<500);
 }
 void engineApiAndMcpShareOwnedLanguageServices(){
    class Model:public a::Model {public:a::ModelReply generate(const a::ModelRequest& request,const CancellationToken&,const std::function<bool(const std::string&)>&)override{
        if(request.messages.back().role==a::MessageRole::Tool)return {"DONE",{},{1,1}};
        return {{},{{"lsp-call","LSP",{{"operation","documentSymbol"},{"filePath","main.cpp"},{"line",1},{"character",1}}}},{1,1}};}};
    Fixture f;agent_ctest::Workspace state;auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>();
    a::EngineOptions options{.decision={.enabled=false}};options.lsp=f.options;options.lsp.deferred=false;options.skills.enabled=false;options.projectContext.enabled=false;options.toolSearch.enabled=false;options.compaction.automatic=false;
    options.sessionsDirectory=state.join("engine");a::Engine engine(model,registry,policy,options);auto session=engine.createSession("fixture",f.root.path());
    const auto answer=engine.run({session.id,"Analyze"}).result.get();CTEST_COMPARE(answer.status,a::RunStatus::Completed);CTEST_COMPARE(answer.text,"DONE");CTEST_COMPARE(engine.session(session.id).messages.size(),4);
    CTEST_CHECK(!engine.runLsp(session.id,f.args()).isError);CTEST_COMPARE(engine.session(session.id).messages.size(),4);CTEST_COMPARE(engine.lspStatus(session.id)["servers"].array().size(),1);
    engine.endSession(session.id);CTEST_CHECK(engine.lspStatus(session.id)["servers"].array().empty());
    options.sessionsDirectory.clear();a::ApiOptions apiOptions{.engine={.decision={.enabled=false}}};apiOptions.engine=options;apiOptions.workingDirectory=f.root.path();apiOptions.stateDirectory=state.join("api");apiOptions.clientTokens={{"society",std::string(48,'a')},{"dreamscapes",std::string(48,'b')}};
    a::Api api(model,registry,policy,apiOptions);auto apiCall=[&](std::string method,ii::json::Object params={},std::string token=std::string(48,'a')){return api.dispatch(method,params,token).result.get().object();};
    CTEST_CHECK(apiCall("agent.info")["lsp_enabled"].flag());const auto id=apiCall("agent.sessions.create",{{"model","fixture"}})["session_id"].text();auto params=f.args();params["session_id"]=id;
    CTEST_CHECK(!apiCall("agent.lsp.query",params)["is_error"].flag());CTEST_THROWS(Error,apiCall("agent.lsp.query",params,std::string(48,'b')));CTEST_COMPARE(apiCall("agent.sessions.get",{{"session_id",id}})["message_count"].int32(),0);
    params["command"]="bad";CTEST_CHECK(apiCall("agent.lsp.query",params)["is_error"].flag());CTEST_COMPARE(apiCall("agent.lsp.status",{{"session_id",id}})["servers"].array().size(),1);
    options.sessionsDirectory=state.join("mcp");auto host=std::make_shared<a::Engine>(model,registry,policy,options);a::McpServerOptions mo;mo.engine=host;mo.model="fixture";mo.workingDirectory=f.root.path();mcp::ServerSession server(a::mcpServerOptions(registry,policy,mo));
    auto rpc=[&](int id,std::string method,ii::json::Object params){server.receive(ii::json::Object{{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",params}});for(int i=0;i<400;++i)for(const auto& value:server.takeMessages(10))if(value.object()["id"]==id)return value.object();throw std::runtime_error("MCP timeout");};
    const auto init=rpc(1,"initialize",{{"protocolVersion","2025-11-25"},{"capabilities",ii::json::Object{}},{"clientInfo",ii::json::Object{{"name","test"},{"version","1"}}}});CTEST_CHECK(ii::json::serialize(init).contains("iisacc/lsp"));server.receive(ii::json::Object{{"jsonrpc","2.0"},{"method","notifications/initialized"}});
    auto result=rpc(2,"tools/call",{{"name","LSP"},{"arguments",f.args()}})["result"].object();CTEST_CHECK_MESSAGE(!result["isError"].flag(),ii::json::serialize(result).data());CTEST_CHECK(result["structuredContent"].object()["result"].text().contains("한글"));
    result=rpc(3,"tools/call",{{"name","iiLocalLLM.agent.lsp.status"},{"arguments",ii::json::Object{}}})["result"].object();CTEST_COMPARE(result["structuredContent"].object()["servers"].array().size(),1);
 }
};
int main(int argc, char** argv)
{
    
    if (argc > 2) { std::cerr << "Expected a case name" << std::endl; return 1; }
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    LspTests tests;
    runner.run("nativeOperationsUsePersistentServerAndPreserveProtocolData", [&] { tests.nativeOperationsUsePersistentServerAndPreserveProtocolData(); });
    runner.run("changedFilesSendVersionedUtf16FullRangeReplacement", [&] { tests.changedFilesSendVersionedUtf16FullRangeReplacement(); });
    runner.run("scopePermissionsAndOwnerIsolation", [&] { tests.scopePermissionsAndOwnerIsolation(); });
    runner.run("cancellationTimeoutAndProtocolErrorsReleaseProcesses", [&] { tests.cancellationTimeoutAndProtocolErrorsReleaseProcesses(); });
    runner.run("schemaAndBoundsRejectBeforeStartingServer", [&] { tests.schemaAndBoundsRejectBeforeStartingServer(); });
    runner.run("transientContentModifiedRetriesWithinTheSameBudget", [&] { tests.transientContentModifiedRetriesWithinTheSameBudget(); });
    runner.run("hostPolicyReceivesTheSameNativeDefinitionDuringRevalidation", [&] { tests.hostPolicyReceivesTheSameNativeDefinitionDuringRevalidation(); });
    runner.run("preparedPathCannotBeRedirectedAfterPermissionPreview", [&] { tests.preparedPathCannotBeRedirectedAfterPermissionPreview(); });
    runner.run("initializationErrorsArePublicErrors", [&] { tests.initializationErrorsArePublicErrors(); });
    runner.run("ignoredLocationsAndHostConfigAreValidated", [&] { tests.ignoredLocationsAndHostConfigAreValidated(); });
    runner.run("queuedCancellationDoesNotWaitForActiveAnalysis", [&] { tests.queuedCancellationDoesNotWaitForActiveAnalysis(); });
    runner.run("engineApiAndMcpShareOwnedLanguageServices", [&] { tests.engineApiAndMcpShareOwnedLanguageServices(); });
    return runner.result();
}
