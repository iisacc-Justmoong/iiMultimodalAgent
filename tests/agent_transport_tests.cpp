#include <iiNetwork/Http.h>
#include <iiSDKCore/IO/LocalStream.h>
#include <iostream>
#include <format>
#include "NativeFixture.h"
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <memory>
#include <iiMultimodalAgent/agent/Api.h>
#include <HttpApiServer.h>
#include <LocalIpcServer.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <chrono>
#include <stdexcept>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
using namespace std::chrono_literals;
namespace a = iiMultimodalAgent::agent;
namespace {
const std::string credential(48, 'a'), otherCredential(48, 'b');
std::string bytes(ii::json::Object value) { return ii::json::serialize(value); }
class Model final : public a::Model {
public:
    std::atomic_int entered = 0, cancelled = 0;
    a::ModelReply generate(const a::ModelRequest& r, const CancellationToken& token, const TextCallback& delta) override {
        ++entered; const auto prompt = r.messages.back().text;
        if (prompt == "wait") {
            while (!token.isCancelled()) std::this_thread::sleep_for(1ms);
            ++cancelled; token.throwIfCancelled();
        }
        const auto value = prompt == "large" ? std::string(8192, 'x') : prompt;
        if (delta) delta(value); return {value, {}, {1, 1, 0, 0}};
    }
};
struct Fixture {
    agent_ctest::Workspace root;
    agent_ctest::Workspace ipcDirectory{iiFileProvider::fsio::path(IIMULTIMODALAGENT_TEST_RESOURCE_ROOT)};
    std::shared_ptr<Model> model = std::make_shared<Model>();
    std::unique_ptr<Service> service;
    std::shared_ptr<a::Api> api;
    std::unique_ptr<LocalIpcServer> ipc;
    std::unique_ptr<HttpApiServer> http;
    explicit Fixture(int timeout = 3000, int buffer = 65536,std::vector<std::string> intercept = {},bool decision = false) {
        if (!root.isValid() || !ipcDirectory.isValid())
            throw std::runtime_error("could not create isolated agent transport workspaces");
        std::clog<<"agent transport IPC workspace "<<ipcDirectory.path()<<std::endl;
        ServiceOptions serviceOptions; serviceOptions.modelsDirectory = root.join("Models");
        service = std::make_unique<Service>(serviceOptions);
        a::ApiOptions options{.engine={.decision={.enabled=false}}}; options.workingDirectory = root.join("work"); if(!iiFileProvider::fsio::ensureDirectory(options.workingDirectory))throw std::runtime_error("Transport fixture unavailable");
        options.engine.decision.enabled=decision;
        options.stateDirectory = root.join("private"); options.clientTokens = {{"society", credential}, {"dreamscapes", otherCredential}};
        options.procedures.intercept=std::move(intercept);
        api = std::make_shared<a::Api>(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), options);
        ipc = std::make_unique<LocalIpcServer>(*service); ipc->setRpcHandler(api);
        if (!ipc->listen(ipcDirectory.join("s")))
            throw std::runtime_error((ipcDirectory.join("s") + ": " + ipc->errorString()));
        std::clog<<"agent transport IPC endpoint "<<ipc->serverName()<<std::endl;
        HttpOptions h; h.requestTimeoutMs = timeout; h.maxBufferedOutputBytes = buffer;
        http = std::make_unique<HttpApiServer>(*service, h); http->setRpcHandler(api);
        if (!http->listen()) throw std::runtime_error(http->errorString());
    }
};
struct Response { int status = 0; std::string body, authenticate; };
Response post(Fixture& f, ii::json::Object value, std::string token = credential,
    std::function<void(bool&,const std::string&)> received={},std::string origin={}) {
    ii::network::HttpRequest request;
    request.url=std::format("http://127.0.0.1:{}/v1/rpc",f.http->port());
    request.proxy.type=ii::network::ProxyType::disabled;
    request.method="POST";request.body=bytes(value);request.timeout=5s;
    request.headers["Content-Type"]="application/json";
    if(!token.empty())request.headers["Authorization"]="Bearer "+token;
    if(!origin.empty())request.headers["Origin"]=origin;
    Response result;
    request.consume=[&](std::string_view chunk){
        result.body.append(chunk);bool stop=false;
        if(received)received(stop,std::string(chunk));
        return !stop;
    };
    auto reply=ii::network::perform_http(std::move(request));
    result.status=static_cast<int>(reply.status);
    for(const auto& [key,value]:reply.headers)if(ii::core::ascii_lower(key)=="www-authenticate")result.authenticate=value;
    return result;
}
ii::json::Object request(std::string method, ii::json::Object params = {}, bool stream = false) {
    return {{"id", "client-request"}, {"method", method}, {"params", params}, {"stream", stream}};
}
ii::json::Object object(const Response& r) { return ii::json::read_document(r.body).value_or(ii::json::Item{}).object(); }
std::vector<ii::json::Object> events(const std::string& body) {
    std::vector<ii::json::Object> result;
    for (const auto& line : ii::core::split_fields(body, '\n')) if (line.starts_with("data: ") && line != "data: [DONE]")
        result.push_back(ii::json::read_document(line.substr(6)).value_or(ii::json::Item{}).object());
    return result;
}
class Native {
public:
    ii::io::LocalStream socket; std::string input;std::vector<ii::json::Object> frames;
    explicit Native(const Fixture& f){
        std::error_code ec;
        socket=ii::io::LocalStream::connect(iiFileProvider::fsio::path(f.ipc->serverName()),1000ms,ec);
        if(!socket)throw std::runtime_error("IPC connect failed: "+ec.message());
    }
    void send(std::string id, std::string method, ii::json::Object params = {}, std::string auth = credential) {
        auto frame=bytes({{"id",id},{"method",method},{"params",params},{"auth",auth}})+'\n';
        std::string_view pending=frame;
        if(!agent_ctest::waitFor([&]{
            auto sent=socket.send(pending);
            if(sent<0)throw std::runtime_error("IPC send failed");
            pending.remove_prefix(sent);return pending.empty();
        },2000))throw std::runtime_error("IPC send timed out");
    }
    void receive() {
        agent_ctest::processFor(1);if(socket.receive(input,1048576)<0)socket.close();
        while (input.contains('\n')) { const auto end = input.find('\n'); frames.push_back(ii::json::read_document(input.substr(0,end)).value_or(ii::json::Item{}).object()); input.erase(0, end + 1); }
    }
    ii::json::Object until(std::string id, std::string field) {
        auto timer=std::chrono::steady_clock::now(); timer=std::chrono::steady_clock::now();
        do { receive(); for (const auto& f : frames) if (f["id"] == id && f.contains(field)) return f; }
        while (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-timer).count() < 4000 && bool(socket));
        throw std::runtime_error("IPC response did not arrive");
    }
};
}
class AgentTransportTests {
public:
    void hostQuantitiesCrossHttpAndDecisionResultCrossesIpc() {
        Fixture f(5000,1024*1024,{"decision_input"},true);Native client(f);
        const auto sid=object(post(f,request("agent.sessions.create",{{"model","fixture"}})))["result"].object().field("session_id");
        client.send("run","agent.run",{{"session_id",sid},{"prompt","work"}});
        for(int pass=0;pass<2;++pass){
            ii::json::Object pending;CTEST_WAIT_VERIFY(([&]{const auto records=object(post(f,request("agent.procedures.list",{{"session_id",sid}})))["result"].object()["procedures"].array();for(const auto& r:records)if(r.object()["kind"]=="decision_input"&&r.object()["phase"]=="waiting"){pending=r.object();return true;}return false;})(),3000);
            ii::json::Object output{{"value_unit","USD"},{"estimates",ii::json::Array{ii::json::Object{{"candidate_id","run"},{"success_gain","100"},{"failure_loss","10"},{"cost","1"},{"success_probability","0.9"}}}},{"evidence",ii::json::Array{}}};
            const auto response=post(f,request("agent.procedures.respond",{{"procedure_id",pending["procedure_id"]},{"response",ii::json::Object{{"action","replace"},{"output",output}}}}));CTEST_COMPARE(response.status,200);
        }
        const auto result=client.until("run","result")["result"].object();CTEST_COMPARE(result["status"],"completed");CTEST_COMPARE(result["decision"].object()["action"],"execute");CTEST_COMPARE(f.model->entered.load(),1);
    }
    void procedureReturnsCrossIpcAndHttpWithoutBlockingControls() {
        Fixture f(5000,1024*1024,{"model"});Native client(f);
        const auto id=object(post(f,request("agent.sessions.create",{{"model","fixture"}})))["result"].object().field("session_id");
        client.send("run","agent.run",{{"session_id",id},{"prompt","original"}});
        ii::json::Object waiting;
        CTEST_WAIT_VERIFY(([&]{client.receive();for(const auto& frame:client.frames){const auto event=frame["data"].object();if(event["event"]=="procedure"&&event["data"].object()["phase"]=="waiting"){waiting=event["data"].object();return true;}}return false;})(),3000);
        const auto listing=post(f,request("agent.procedures.list",{{"session_id",id}}));CTEST_COMPARE(listing.status,200);
        CTEST_CHECK(!object(listing)["result"].object()["procedures"].array().empty());
        CTEST_COMPARE(post(f,request("agent.procedures.respond",{{"procedure_id",waiting["procedure_id"]},{"response",ii::json::Object{{"action","continue"}}}}),otherCredential).status,404);
        const ii::json::Object response{{"action","replace"},{"output",ii::json::Object{{"text","host via HTTP"},{"tool_calls",ii::json::Array{}}}}};
        CTEST_COMPARE(post(f,request("agent.procedures.respond",{{"procedure_id",waiting["procedure_id"]},{"response",response}})).status,200);
        CTEST_COMPARE(client.until("run","result")["result"].object()["text"],"host via HTTP");
        bool responded=false, resumeAccepted=false;
        auto stream=post(f,request("agent.run",{{"session_id",id},{"prompt","next"}},true),credential,[&](bool&,const std::string& chunk){
            if(responded||!chunk.contains("waiting"))return;
            const auto list=object(post(f,request("agent.procedures.list",{{"session_id",id}})))["result"].object()["procedures"].array();
            for(const auto& value:list)if(value.object()["phase"]=="waiting"){
                responded=true;client.send("resume","agent.procedures.respond",{{"procedure_id",value.object()["procedure_id"]},{"response",ii::json::Object{{"action","continue"}}}});
                resumeAccepted=client.until("resume","result")["result"].object()["accepted"].flag();break;
            }
        });
        CTEST_COMPARE(stream.status,200);CTEST_CHECK(responded);CTEST_CHECK(resumeAccepted);CTEST_CHECK(stream.body.contains("procedure"));CTEST_CHECK(stream.body.contains("data: [DONE]"));
    }
    void authSessionsForkAndEventOrder() {
        Fixture f;
        const auto unauth = post(f, request("agent.info"), {}); CTEST_COMPARE(unauth.status, 401); CTEST_CHECK(unauth.authenticate.starts_with("Bearer"));
        CTEST_COMPARE(object(unauth)["error"].object()["code"].text(), "unauthorized");
        CTEST_COMPARE(post(f, request("agent.info"), "invalid").status, 401);
        CTEST_COMPARE(post(f, request("agent.info"), credential, {}, "https://example.com").status, 403);
        auto invalid = request("agent.info"); invalid["auth"] = credential; CTEST_COMPARE(post(f, invalid).status, 400);
        Native client(f); client.send("bad", "agent.info", {}, "wrong");
        CTEST_COMPARE(client.until("bad", "error")["error"].object()["code"].text(), "unauthorized");
        const auto created = post(f, request("agent.sessions.create", {{"model", "fixture"}})); CTEST_COMPARE(created.status, 200);
        const auto id = object(created)["result"].object().field("session_id"); CTEST_CHECK(id.is_text());
        client.send("run", "agent.run", {{"session_id", id}, {"prompt", "안녕 🌍"}});
        CTEST_COMPARE(client.until("run", "result")["result"].object()["text"].text(), "안녕 🌍");
        std::vector<ii::json::Object> runFrames; for (const auto& frame : client.frames) if (frame["id"] == "run") runFrames.push_back(frame);
        CTEST_COMPARE(runFrames.front()["event"].text(), "accepted"); CTEST_CHECK(runFrames.back().contains("result"));
        CTEST_COMPARE(runFrames[runFrames.size() - 2]["data"].object()["event"].text(), "finished");
        const auto get = post(f, request("agent.sessions.get", {{"session_id", id}})); CTEST_COMPARE(get.status, 200);
        CTEST_COMPARE(object(get)["result"].object()["message_count"].int32(), 2);
        CTEST_COMPARE(post(f, request("agent.sessions.get", {{"session_id", id}}), otherCredential).status, 404);
        const auto fork = post(f, request("agent.sessions.fork", {{"session_id", id}})); CTEST_COMPARE(fork.status, 200);
        const auto forkId = object(fork)["result"].object().field("session_id"); CTEST_CHECK(forkId != id);
        const auto stream = post(f, request("agent.run", {{"session_id", forkId}, {"prompt", "continued"}}, true));
        CTEST_COMPARE(stream.status, 200); CTEST_CHECK(stream.body.ends_with("data: [DONE]\n\n"));
        const auto frames = events(stream.body); CTEST_COMPARE(frames.front()["event"].text(), "accepted");
        CTEST_COMPARE(frames.back()["event"].text(), "done"); CTEST_COMPARE(frames.back()["result"].object()["text"].text(), "continued");
        CTEST_CHECK(!stream.body.contains(credential));
    }
    void crossTransportCancellationAndDisconnect() {
        Fixture f; Native client(f);
        const auto create = post(f, request("agent.sessions.create", {{"model", "fixture"}}));
        const auto id = object(create)["result"].object().field("session_id");
        client.send("run", "agent.run", {{"session_id", id}, {"prompt", "wait"}});
        const auto accepted = client.until("run", "request_id"); CTEST_WAIT_COMPARE(f.model->entered.load(), 1);
        CTEST_COMPARE(post(f, request("agent.status", {{"request_id", accepted.field("request_id")}}), otherCredential).status, 404);
        const auto cancelled = post(f, request("agent.cancel", {{"request_id", accepted.field("request_id")}})); CTEST_COMPARE(cancelled.status, 200);
        CTEST_COMPARE(client.until("run", "result")["result"].object()["status"].text(), "cancelled");
        bool aborted = false;
        post(f, request("agent.run", {{"session_id", id}, {"prompt", "wait"}}, true), credential,
            [&](bool& stop, const std::string&) { if (f.model->entered.load() >= 2) { aborted = true; stop=true; } });
        CTEST_CHECK(aborted);
        CTEST_WAIT_DEFAULT(f.model->cancelled.load() >= 2);
        client.send("disconnect", "agent.run", {{"session_id", id}, {"prompt", "wait"}});
        client.until("disconnect", "request_id"); CTEST_WAIT_COMPARE(f.model->entered.load(), 3);
        client.socket.close(); CTEST_WAIT_COMPARE(f.model->cancelled.load(), 3);
    }
    void timeoutAndShutdown() {
        // The model deliberately waits for cancellation. Allow persisted run
        // admission to finish under disk load before testing its HTTP deadline.
        Fixture f(3000, 2048);
        // Session creation writes to disk and is setup, not the operation
        // whose deliberately short HTTP deadline this test exercises.
        Native client(f);client.send("create","agent.sessions.create",{{"model","fixture"}});
        const auto created=client.until("create","result");
        const auto id=created["result"].object().field("session_id");CTEST_CHECK(id.is_text());
        const auto timed = post(f, request("agent.run", {{"session_id", id}, {"prompt", "wait"}})); CTEST_COMPARE(timed.status, 504);
        CTEST_WAIT_COMPARE(f.model->cancelled.load(), 1);
        client.send("run", "agent.run", {{"session_id", id}, {"prompt", "wait"}});
        client.until("run", "request_id"); CTEST_WAIT_COMPARE(f.model->entered.load(), 2);
        f.ipc->close(); f.http->close(); f.api->close(); CTEST_COMPARE(f.model->cancelled.load(), 2);
    }
    void streamOverflowHasIndependentDeadline() {
        Fixture f(3000, 2048);
        const auto create = post(f, request("agent.sessions.create", {{"model", "fixture"}}));
        CTEST_CHECK_MESSAGE(create.status == 200, create.body.data());
        const auto id = object(create)["result"].object().field("session_id");
        const auto large = post(f, request("agent.run", {{"session_id", id}, {"prompt", "large"}}, true));
        const auto frames = events(large.body); CTEST_CHECK(!frames.empty());
        CTEST_COMPARE(frames.back()["error"].object()["code"].text(), "resource_limit");
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    AgentTransportTests tests;
    runner.run("hostQuantitiesCrossHttpAndDecisionResultCrossesIpc", [&] { tests.hostQuantitiesCrossHttpAndDecisionResultCrossesIpc(); });
    runner.run("procedureReturnsCrossIpcAndHttpWithoutBlockingControls", [&] { tests.procedureReturnsCrossIpcAndHttpWithoutBlockingControls(); });
    runner.run("authSessionsForkAndEventOrder", [&] { tests.authSessionsForkAndEventOrder(); });
    runner.run("crossTransportCancellationAndDisconnect", [&] { tests.crossTransportCancellationAndDisconnect(); });
    runner.run("timeoutAndShutdown", [&] { tests.timeoutAndShutdown(); });
    runner.run("streamOverflowHasIndependentDeadline", [&] { tests.streamOverflowHasIndependentDeadline(); });
    return runner.result();
}
