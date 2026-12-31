#include "ChildFixture.h"
#include "NativeFixture.h"
#include <format>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/GraphQL.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iiMultimodalAgent/mcp/Server.h>
#include <iiFileProviderPresentation.h>
#include "../tools/GraphQLConfig.h"
#include "../third_party/cpp-httplib/httplib.h"
#include "CTestSupport.h"
#include "EventWait.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/un.h>
#endif

namespace a=iiMultimodalAgent::agent;
namespace m=iiMultimodalAgent::mcp;
namespace {
struct Cleanup {
    std::filesystem::path root;
    ~Cleanup(){try{iiFileProvider::native::Presentation::cancelPending(root);}catch(...){}}
};
struct Endpoint {
    httplib::Server server;std::thread thread;int port;std::atomic_int calls=0;
    Endpoint() {
        server.Post("/graphql",[this](const auto& request,auto& response) {
            ++calls;
            if(request.get_header_value("Authorization")!="Bearer test-secret") {response.status=401;return;}
            const auto payload=ii::json::read_document(std::string(request.body)).value_or(ii::json::Item{}).object();
            const auto query=payload["query"].text();
            if(query=="errors")response.set_content("{\"data\":null,\"errors\":[{\"message\":\"failed\"}]}","application/graphql-response+json");
            else if(query=="invalid") {response.status=400;response.set_content("{\"errors\":[{\"message\":\"invalid query\"}]}","application/graphql-response+json");}
            else if(query=="redirect")response.set_redirect("/graphql",302);
            else if(query=="slow") {std::this_thread::sleep_for(std::chrono::milliseconds(150));response.set_content("{\"data\":{}}","application/json");}
            else if(query=="oversize")response.set_content(std::string(2048,'x'),"application/json");
            else response.set_content(ii::json::serialize(ii::json::Object{{"data",ii::json::Object{{"query",query},{"variables",payload["variables"]},{"operationName",payload["operationName"]}}}}),"application/json");
        });
        port=server.bind_to_any_port("127.0.0.1");if(port<1)throw std::runtime_error("Cannot bind test endpoint");
        thread=std::thread([this]{server.listen_after_bind();});server.wait_until_ready();
    }
    ~Endpoint(){server.stop();thread.join();}
    std::string url()const{return std::format("http://127.0.0.1:{}/graphql",port);}
    a::GraphQLOptions options()const {a::GraphQLOptions o;o.endpoints["fixture"]={url(),"Bearer test-secret"};o.maxResponseBytes=1024;return o;}
};
ii::json::Object arguments(std::string query="query Test($v: String) { echo(v: $v) }") {
    return {{"endpoint","fixture"},{"query",query},{"variables",ii::json::Object{{"v","hello"}}},{"operation_name","Test"}};
}
class WorkflowModel final:public a::Model {
public:
    a::ModelReply generate(const a::ModelRequest& request,const iiLocalLLM::CancellationToken& token,
        const iiLocalLLM::TextCallback&) override {
        token.throwIfCancelled();
        if(!request.messages.empty() && request.messages.back().role==a::MessageRole::Tool)
            return {"WORKFLOW_COMPLETE "+request.messages.back().text};
        for(const auto& message:request.messages)
            if(message.role==a::MessageRole::User && message.text.contains("WORKFLOW_SKILL"))
                return {{},{{"skill-graphql","GraphQL",arguments()}}};
        return {"unexpected"};
    }
};
ii::json::Object mcpRequest(int id,const std::string& method,const ii::json::Object& params={}) {
    return {{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",params}};
}
ii::json::Object mcpCall(m::ServerSession& server,int id,const std::string& name,const ii::json::Object& args={}) {
    server.receive(mcpRequest(id,"tools/call",{{"name",name},{"arguments",args}}));
    const auto messages=server.takeMessages(30000);
    if(messages.size()!=1)throw std::runtime_error("MCP workflow response missing");
    return messages.front().object()["result"].object();
}
ii::json::Object receive(agent_ctest::Conversation& child,int expected) {
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(60);
    while(std::chrono::steady_clock::now()<deadline) {
        auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
        const auto reply=ii::json::read_document(child.line(static_cast<int>(remaining)));
        if(reply&&reply->is_object()&&reply->object()["id"]==expected)return reply->object();
    }
    throw std::runtime_error("CLI MCP response missing");
}
void send(agent_ctest::Conversation& process,const ii::json::Object& value){process.send(ii::json::serialize(value)+"\n");}
void save(const std::string& path,const std::string& data) {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(file,filePathForIO) || agent_files::write(file,data)!=data.size())throw std::runtime_error("Cannot write test configuration");
    file.close();if(!iiFileProvider::fsio::setMode(path,std::filesystem::perms::owner_read|std::filesystem::perms::owner_write))throw std::runtime_error("Cannot protect test configuration");
}
ii::json::Object cli(const std::vector<std::string>& args) {
    auto reply=agent_ctest::run(iiFileProvider::fsio::PathInfo(agent_ctest::executable()).parent()+"/iimagent",args,{},60000);
    if(reply.code!=0)throw std::runtime_error("CLI failed: "+reply.diagnostic);
    const auto result=ii::json::read_document(reply.output).value_or(ii::json::Item{});
    if(!result.is_object())throw std::runtime_error("CLI returned invalid JSON");return result.object();
}
}
class GraphQLTests {
public:
    void nativeTransportAndPermission() {
        Endpoint endpoint;auto registry=std::make_shared<a::ToolRegistry>();registry->add(a::graphQLTool(endpoint.options()));
        a::ToolContext context;context.sessionId="test";
        a::ToolRunner denied(registry,std::make_shared<a::RulePolicy>());
        CTEST_CHECK(denied.run({"denied","GraphQL",arguments()},context).isError);CTEST_COMPARE(endpoint.calls.load(),0);
        a::ToolRunner allowed(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        const auto result=allowed.run({"query","GraphQL",arguments()},context);
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
        CTEST_COMPARE(result.data["data"].object()["variables"].object()["v"],"hello");
        CTEST_COMPARE(result.data["data"].object()["operationName"],"Test");CTEST_COMPARE(endpoint.calls.load(),1);
        const auto failed=allowed.run({"error","GraphQL",arguments("errors")},context);
        CTEST_CHECK(failed.isError);CTEST_COMPARE(failed.data["errors"].array().front().object()["message"],"failed");
        const auto invalid=allowed.run({"invalid","GraphQL",arguments("invalid")},context);
        CTEST_CHECK(invalid.isError);CTEST_COMPARE(invalid.data["errors"].array().front().object()["message"],"invalid query");
        CTEST_CHECK(allowed.run({"large","GraphQL",arguments("oversize")},context).isError);
        const auto redirectBefore=endpoint.calls.load();
        CTEST_CHECK(allowed.run({"redirect","GraphQL",arguments("redirect")},context).isError);
        CTEST_COMPARE(endpoint.calls.load(),redirectBefore+1);
        CTEST_CHECK(allowed.run({"bad","GraphQL",{{"endpoint","http://127.0.0.1"},{"query","x"}}},context).isError);
        const auto before=endpoint.calls.load();context.cancellation.cancel();
        CTEST_THROWS(iiLocalLLM::Error,allowed.run({"cancel","GraphQL",arguments()},context));
        CTEST_COMPARE(endpoint.calls.load(),before);
        auto slowOptions=endpoint.options();slowOptions.timeoutMs=25;
        auto slowRegistry=std::make_shared<a::ToolRegistry>();slowRegistry->add(a::graphQLTool(slowOptions));
        a::ToolRunner slow(slowRegistry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        a::ToolContext active;active.sessionId="slow";
        CTEST_CHECK(slow.run({"slow","GraphQL",arguments("slow")},active).isError);
    }
    void workflowUsesNativeGraphqlWithCrudShellAndSkill() {
#if defined(__unix__) || defined(__APPLE__)
        Endpoint endpoint;agent_ctest::Workspace root;
        Cleanup cleanup{iiFileProvider::fsio::path(root.path())};
        const auto work=root.join("work");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work+"/.claude/skills/workflow"));
        save(work+"/.claude/skills/workflow/SKILL.md","---\ndescription: Workflow\ndisable-model-invocation: true\n---\nWORKFLOW_SKILL $ARGUMENTS");
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);registry->add(a::graphQLTool(endpoint.options()));
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");options.toolSearch.enabled=false;
        auto engine=std::make_shared<a::Engine>(std::make_shared<WorkflowModel>(),registry,policy,options);
        a::McpServerOptions config;config.workingDirectory=work;config.engine=engine;config.model="fixture";
        m::ServerSession server(a::mcpServerOptions(registry,policy,config));
        server.receive(mcpRequest(1,"initialize",{{"protocolVersion","2025-11-25"},{"capabilities",ii::json::Object{}},{"clientInfo",ii::json::Object{{"name","test"},{"version","1"}}}}));
        const auto initialized=server.takeMessages(30000);CTEST_CHECK(initialized.size()==1 && initialized.front().object().contains("result"));
        server.receive({{"jsonrpc","2.0"},{"method","notifications/initialized"}});
        CTEST_CHECK(!mcpCall(server,2,"Write",{{"path","file.txt"},{"content","before"}})["isError"].flag());
        CTEST_CHECK(!mcpCall(server,3,"Read",{{"path","file.txt"}})["isError"].flag());
        CTEST_CHECK(!mcpCall(server,4,"Edit",{{"path","file.txt"},{"old_string","before"},{"new_string","after"}})["isError"].flag());
        const auto gql=mcpCall(server,5,"GraphQL",arguments());
        CTEST_CHECK_MESSAGE(!gql["isError"].flag(),(ii::json::serialize(gql)).c_str());
        CTEST_COMPARE(gql["structuredContent"].object()["data"].object()["variables"].object()["v"],"hello");
        CTEST_CHECK(!mcpCall(server,6,"Bash",{{"command","printf workflow"}})["isError"].flag());
        const auto skill=mcpCall(server,7,"iiLocalLLM.agent.run",{{"skill","workflow"},{"skill_arguments","go"}});
        CTEST_CHECK_MESSAGE(skill["structuredContent"].object()["text"].text().contains("WORKFLOW_COMPLETE"),(ii::json::serialize(skill)).c_str());
        CTEST_COMPARE(endpoint.calls.load(),2);
        CTEST_CHECK(!mcpCall(server,8,"Delete",{{"path","file.txt"}})["isError"].flag());
        CTEST_CHECK(!agent_ctest::exists(work+"/file.txt"));server.close();
#endif
    }
    void configAndMcpExecutable() {
#if defined(__unix__) || defined(__APPLE__)
        Endpoint endpoint;agent_ctest::Workspace root;Cleanup cleanup{iiFileProvider::fsio::path(root.path())};
        CTEST_CHECK(root.isValid());const auto work=root.join("work");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work));
        const auto config=root.join("graphql.json");iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(config);CTEST_CHECK(agent_files::openWrite(file,filePathForIO));
        agent_files::write(file,ii::json::serialize(ii::json::Object{{"endpoints",ii::json::Object{{"fixture",ii::json::Object{{"url",endpoint.url()},{"authorization","Bearer test-secret"}}}}}}));
        file.close();CTEST_CHECK(iiFileProvider::fsio::setMode(config,std::filesystem::perms::owner_read|std::filesystem::perms::owner_write));
        const auto parsed=iiLocalLLMClient::graphQLConfig(config,work);CTEST_COMPARE(parsed.endpoints.size(),1);
        agent_ctest::Conversation process(agent_ctest::launch(iiFileProvider::fsio::PathInfo(agent_ctest::executable()).parent()+"/iimagent-mcp",{"--workspace",work,"--graphql-config",config,"--allow","GraphQL","--no-apps"},{},nullptr));
        send(process,{{"jsonrpc","2.0"},{"id",1},{"method","initialize"},{"params",ii::json::Object{{"protocolVersion","2025-11-25"},{"capabilities",ii::json::Object{}},{"clientInfo",ii::json::Object{{"name","fixture"},{"version","1"}}}}}});
        CTEST_CHECK(receive(process,1).contains("result"));
        send(process,{{"jsonrpc","2.0"},{"method","notifications/initialized"}});
        send(process,{{"jsonrpc","2.0"},{"id",2},{"method","tools/call"},{"params",ii::json::Object{{"name","GraphQL"},{"arguments",arguments()}}}});
        const auto response=receive(process,2);const auto result=response["result"].object();
        CTEST_CHECK_MESSAGE(!result["isError"].flag(),(ii::json::serialize(response)).c_str());
        CTEST_COMPARE(result["structuredContent"].object()["data"].object()["variables"].object()["v"],"hello");
        CTEST_COMPARE(endpoint.calls.load(),1);CTEST_COMPARE(agent_ctest::collect(process.process,60000).code,0);
#endif
    }
    void daemonAndCliCallGraphQLDirectly() {
#if defined(__unix__) || defined(__APPLE__)
        Endpoint endpoint;agent_ctest::Workspace root;Cleanup cleanup{iiFileProvider::fsio::path(root.path())};CTEST_CHECK(root.isValid());
        const auto work=root.join("work"),models=root.join("models");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work));CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(models));
        agent_ctest::Workspace ipcDirectory;
        CTEST_CHECK(ipcDirectory.isValid());
        const auto socket=ipcDirectory.join("s");
        CTEST_CHECK_MESSAGE(socket.size() < std::ptrdiff_t(sizeof(sockaddr_un{}.sun_path)), (socket).c_str());
        const auto config=root.join("graphql.json"),credentials=root.join("clients.json"),token=root.join("token"),decision=root.join("decision.json");
        const auto secret=std::string(48,'a');
        save(token,secret);save(credentials,ii::json::serialize(ii::json::Object{{"fixture",std::string(secret)}}));
        save(config,ii::json::serialize(ii::json::Object{{"endpoints",ii::json::Object{{"fixture",ii::json::Object{{"url",endpoint.url()},{"authorization","Bearer test-secret"}}}}}}));
        save(decision,"{\"enabled\":false}");
        const auto sessionFile=root.join("session.json"),queryFile=root.join("query.json");
        save(sessionFile,ii::json::serialize(ii::json::Object{{"model","fixture"}}));
        save(queryFile,ii::json::serialize(arguments()));
        auto daemon=agent_ctest::launch(iiFileProvider::fsio::PathInfo(agent_ctest::executable()).parent()+"/iiMultimodalAgentD",{"--socket",socket,"--models-root",models,"--agent-workspace",work,"--agent-state",root.join("state"),
            "--agent-credentials",credentials,"--agent-graphql-config",config,"--agent-decision",decision,"--agent-allow","GraphQL","--agent-no-apps","--agent-no-web-fetch"},{},nullptr);
        auto waiting=std::chrono::steady_clock::now();waiting=std::chrono::steady_clock::now();
        while(!agent_ctest::exists(socket) && !iiMultimodalAgent::child::exit(daemon) && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-waiting).count()<60000)std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CTEST_CHECK_MESSAGE(agent_ctest::exists(socket),iiMultimodalAgent::child::receive(daemon.error()).data());
        const std::vector<std::string> prefix{"--socket",socket,"--auth-file",token};
        auto invoke=[&](std::vector<std::string> args){auto options=prefix;options.append_range(args);return cli(options);};
        const auto session=invoke({"rpc","agent.sessions.create",sessionFile})["session_id"].text();
        CTEST_CHECK(!session.empty());
        const auto result=invoke({"agent","graphql","execute",session,queryFile});
        CTEST_CHECK_MESSAGE(result["is_error"].is_boolean() && !result["is_error"].flag(),(ii::json::serialize(result)).c_str());
        CTEST_CHECK_MESSAGE(result["result"].object()["data"].object()["variables"].object()["v"]=="hello",(ii::json::serialize(result)).c_str());
        CTEST_COMPARE(endpoint.calls.load(),1);
        iiMultimodalAgent::child::stop(daemon);CTEST_CHECK(iiMultimodalAgent::child::exit(daemon).has_value());
#endif
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    GraphQLTests tests;
    runner.run("nativeTransportAndPermission", [&] { tests.nativeTransportAndPermission(); });
    runner.run("workflowUsesNativeGraphqlWithCrudShellAndSkill", [&] { tests.workflowUsesNativeGraphqlWithCrudShellAndSkill(); });
    runner.run("configAndMcpExecutable", [&] { tests.configAndMcpExecutable(); });
    runner.run("daemonAndCliCallGraphQLDirectly", [&] { tests.daemonAndCliCallGraphQLDirectly(); });
    return runner.result();
}
