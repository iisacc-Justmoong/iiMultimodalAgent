#include "ChildFixture.h"
#include <iiSDKCore/Core/Text/Uri.h>
#include <iostream>
#include "NativeFixture.h"
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <iiMultimodalAgent/mcp/HttpClient.h>
#include <iiMultimodalAgent/agent/McpTools.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <chrono>
#include <thread>

using namespace iiLocalLLM; using namespace iiMultimodalAgent;
using namespace std::chrono_literals;
namespace m = iiMultimodalAgent::mcp;
namespace {
struct Peer {
    std::optional<agent_ctest::Conversation> process;
    std::string url;
    explicit Peer(std::string mode = "normal", std::vector<std::string> extra = {}) {
        std::vector<std::string> command{"-B", MCP_HTTP_PEER,mode};
        command.append_range(extra);process.emplace(agent_ctest::launch(MCP_TEST_PYTHON,command,{},nullptr));
        url=ii::core::trim_ascii(process->line(3000));
        if(!ii::core::parse_uri(url)) throw std::runtime_error("Invalid HTTP peer URL");
    }
    m::HttpOptions options() const {
        m::HttpOptions o; o.endpoint = url; o.requestTimeoutMs = 3000;
        o.initializeTimeoutMs = 3000; o.shutdownTimeoutMs = 100;
        o.bearerToken = [] { return "test-credential"; }; return o;
    }
};
template<class F> void checkError(F f, ErrorCode code) {
    try { f(); agent_ctest::fail(__FILE__, __LINE__, "Expected error"); }
    catch (const Error& e) { CTEST_COMPARE(e.code(), code); }
}
}
class McpHttpTests {
public:
    void initTestCase() {
        CTEST_CHECK_MESSAGE(iiFileProvider::fsio::PathInfo(std::string(MCP_TEST_PYTHON)).regular(), MCP_TEST_PYTHON);
    }
    void jsonLifecycleAndToolAdapter() {
        Peer peer; auto client = std::make_shared<m::HttpClient>(peer.options());
        CTEST_CHECK(client->isConnected()); CTEST_COMPARE(client->protocolVersion(), "2025-11-25");
        CTEST_COMPARE(client->listTools().size(), 1);
        const auto result = client->callTool("echo", {{"value", "로컬 앱"}});
        CTEST_COMPARE(result["structuredContent"].object()["value"].text(), "로컬 앱");
        auto tools = agent::mcpTools(client, {"app", "com.iisacc.fixture"});
        CTEST_COMPARE(tools.size(), 1);
        const auto imported = tools[0].execute({{"value", "adapter"}}, {});
        CTEST_COMPARE(imported.data["value"].text(), "adapter");
        CTEST_CHECK(imported.text.contains("\"value\":\"adapter\""));
        auto state = client->request("test/state");
        CTEST_COMPARE(state["initializations"].int32(), 1); CTEST_CHECK(state["headersValid"].flag());
        client->close(); CTEST_CHECK(!client->isConnected()); CTEST_CHECK(client->isClosed());
    }
    void sseReverseRequestsProgressAndConcurrency() {
        Peer peer;
        m::HttpClient* connectedClient = nullptr;
        m::ClientOptions c; c.capabilities = {{"sampling", ii::json::Object{}}};
        c.requestHandlers["sampling/createMessage"] = [&](const auto&, const auto&) {
            connectedClient->request("ping");
            return ii::json::Object{{"model", "host"}, {"role", "assistant"},
                {"content", ii::json::Object{{"type", "text"}, {"text", "host-result"}}}};
        };
        c.roots = {ii::json::Object{{"uri", "file:///workspace"}}};
        auto http = peer.options(); http.maxServerRequests = 16;
        m::HttpClient client(http, c); connectedClient = &client;
        for (int round = 0; round < 5; ++round) {
        std::vector<std::future<ii::json::Object>> calls;
        for (int n = 0; n < 8; ++n) calls.push_back(std::async(std::launch::async, [&, n] {
            return client.request("test/reverse", {{"value", n}});
        }));
        try { for (int n = 0; n < 8; ++n) {
            const auto r = calls[n].get(); CTEST_COMPARE(r["value"].int32(), n);
            CTEST_COMPARE(r["sample"].text(), "host-result");
            CTEST_COMPARE(r["roots"].array().size(), 1);
        } } catch (...) {
            iiMultimodalAgent::child::tail(peer.process->process,peer.process->diagnostic,65536);
            std::clog << peer.process->diagnostic; throw;
        }
        }
        std::vector<double> progress;
        CTEST_COMPARE(client.request("test/progress", {}, {}, [&](const auto& p) {
            progress.push_back(p["progress"].number());
        })["text"].text(), "분할된 UTF-8");
        CTEST_COMPARE(progress, (std::vector<double>{1, 2}));
        client.request("test/notify");
        std::vector<ii::json::Object> received;
        CTEST_WAIT_DEFAULT(([&] { received.append_range(client.takeNotifications()); return !received.empty(); })());
        CTEST_COMPARE(received.front()["method"].text(), "notifications/tools/list_changed");
    }
    void resumeWithoutReposting() {
        Peer peer; m::HttpClient client(peer.options());
        const auto start = std::chrono::steady_clock::now();
        CTEST_COMPARE(client.request("test/resume")["resumed"].flag(), true);
        CTEST_CHECK(std::chrono::steady_clock::now() - start >= 70ms);
        auto state = client.request("test/state");
        CTEST_COMPARE(state["resumePosts"].int32(), 1); CTEST_COMPARE(state["resumeGets"].int32(), 1);
    }
    void initializationCanResumeThroughSse() {
        Peer peer("resume-initialize"); m::HttpClient client(peer.options());
        CTEST_CHECK(client.isConnected()); CTEST_COMPARE(client.listTools().size(), 1);
        const auto state = client.request("test/state");
        CTEST_COMPARE(state["initializations"].int32(), 1); CTEST_CHECK(state["headersValid"].flag());
    }
    void largeRetryDoesNotReconnectEarly() {
        Peer peer; auto o = peer.options(); o.reconnectDelayMs = 0;
        m::HttpClient client(o);
        checkError([&] { client.request("test/resume-long", {}, {}, {}, 150); }, ErrorCode::Timeout);
        CTEST_COMPARE(client.request("test/state")["resumeGets"].int32(), 0);
    }
    void postHasItsOwnDeadline() {
        Peer peer; auto o = peer.options(); o.initializeTimeoutMs = 150;
        m::HttpClient client(o);
        CTEST_CHECK(client.request("test/slow-headers", {}, {}, {}, 1000)["ok"].flag());
    }
    void cancellationTimeoutAndNoReplay() {
        Peer peer; m::HttpClient client(peer.options()); CancellationToken token;
        std::promise<void> started; auto ready = started.get_future();
        auto work = std::async(std::launch::async, [&] {
            checkError([&] { client.request("test/wait", {}, token, [&](const auto&) { started.set_value(); }); }, ErrorCode::Cancelled);
        });
        CTEST_CHECK(ready.wait_for(2s) == std::future_status::ready); token.cancel(); work.get();
        try { client.request("test/wait", {}, {}, {}, 100); agent_ctest::fail(__FILE__, __LINE__, "Expected HTTP request timeout"); }
        catch (const Error& error) {
            const auto* timeout = dynamic_cast<const m::RequestTimeoutError*>(&error);
            CTEST_CHECK(timeout); CTEST_COMPARE(timeout->code(), ErrorCode::Timeout);
            CTEST_COMPARE(timeout->method(), "test/wait"); CTEST_COMPARE(timeout->timeoutMs(), 100);
            CTEST_CHECK(timeout->elapsedMs() >= 100); CTEST_CHECK(timeout->submitted());
        }
        CTEST_WAIT_COMPARE(client.request("test/state")["cancelled"].int32(), 2);
        checkError([&] { client.request("test/disconnect"); }, ErrorCode::RuntimeFailure);
        CTEST_COMPARE(client.request("test/state")["disconnectPosts"].int32(), 1);
        checkError([&] { client.request("test/drop"); }, ErrorCode::RuntimeFailure);
        CTEST_COMPARE(client.request("test/state")["droppedPosts"].int32(), 1);
    }
    void expiredSessionReinitializesWithoutReplayingTools() {
        Peer peer; auto client = std::make_shared<m::HttpClient>(peer.options());
        auto tools = agent::mcpTools(client, {"app", {}});
        std::promise<void> accepted; auto waiting = accepted.get_future();
        auto oldRequest = std::async(std::launch::async, [&] {
            try { client->request("test/wait", {}, {}, [&](const auto&) { accepted.set_value(); }); return 0; }
            catch (const m::HttpError& e) { return e.statusCode(); }
        });
        CTEST_CHECK(waiting.wait_for(2s) == std::future_status::ready);
        try { client->request("test/expire"); agent_ctest::fail(__FILE__, __LINE__, "Expected expired session"); }
        catch (const m::HttpError& e) { CTEST_COMPARE(e.statusCode(), 404); }
        CTEST_COMPARE(oldRequest.get(), 404);
        CTEST_CHECK(!client->isClosed());
        CTEST_WAIT_DEFAULT(client->isConnected() && client->connectionGeneration() == 2);
        auto state = client->request("test/state");
        CTEST_COMPARE(state["initializations"].int32(), 2); CTEST_COMPARE(state["expirePosts"].int32(), 1);
        checkError([&] { tools[0].execute({{"value", "stale-schema"}}, {}); }, ErrorCode::RuntimeFailure);
        CTEST_COMPARE(client->callTool("echo", {{"value", "new-session"}})["structuredContent"].object()["value"].text(), "new-session");
    }
    void authenticationAndRedirectIsolation() {
        Peer peer; auto o = peer.options(); o.bearerToken = [] { return "wrong-secret"; };
        try { m::HttpClient bad(o); agent_ctest::fail(__FILE__, __LINE__, "Expected HTTP 401"); }
        catch (const m::HttpError& e) {
            CTEST_COMPARE(e.statusCode(), 401); CTEST_CHECK(e.wwwAuthenticate().contains("Bearer"));
            CTEST_CHECK(!std::string(e.what()).contains("wrong-secret"));
        }
        m::HttpClient client(peer.options());
        try { client.request("test/redirect"); agent_ctest::fail(__FILE__, __LINE__, "Redirect must not be followed"); }
        catch (const m::HttpError& e) { CTEST_COMPARE(e.statusCode(), 307); }
        CTEST_COMPARE(client.request("test/state")["redirectTargetHits"].int32(), 0);
    }
    void separateClientsAndNoEventChannel() {
        Peer peer; auto options = peer.options(); options.listenForNotifications = false;
        m::HttpClient first(options), second(options);
        const auto one = first.request("test/session")["session"].text();
        const auto two = second.request("test/session")["session"].text();
        CTEST_CHECK(!one.empty() && !two.empty() && one != two);
        first.close();
        CTEST_COMPARE(second.request("test/session")["session"].text(), two);
    }
    void tlsRejectsAnUntrustedCertificate() {
        const auto openssl = agent_ctest::findProgram("openssl");
        if (openssl.empty()) agent_ctest::skip("TLS certificate fixture requires the OpenSSL command line tool");
        agent_ctest::Workspace dir; CTEST_CHECK(dir.isValid());
        const auto cert = dir.join("test-cert.pem"), key = dir.join("test-key.pem");
        auto generator=agent_ctest::run(openssl, {"req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
            "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1", "-keyout", key, "-out", cert},{},10000);
        CTEST_COMPARE(generator.code,0);
        Peer peer("tls", {cert, key});
        checkError([&] { m::HttpClient client(peer.options()); }, ErrorCode::RuntimeFailure);
    }
    void invalidInputAndBounds() {
        Peer peer; auto o = peer.options(); o.endpoint = "http://example.com/mcp";
        checkError([&] { m::HttpClient c(o); }, ErrorCode::InvalidArgument);
        o = peer.options(); o.headers.insert_or_assign("Mcp-Session-Id", "injected");
        checkError([&] { m::HttpClient c(o); }, ErrorCode::InvalidArgument);
        o = peer.options(); o.headers.insert_or_assign("X-Host", "bad\r\nheader");
        checkError([&] { m::HttpClient c(o); }, ErrorCode::InvalidArgument);
        o = peer.options(); o.headers.insert_or_assign("X-Host\n", "value");
        checkError([&] { m::HttpClient c(o); }, ErrorCode::InvalidArgument);
        o = peer.options(); o.maxMessageBytes = 1024; o.maxQueuedBytes = 2048;
        m::HttpClient limited(o);
        checkError([&] { limited.request("test/oversize"); }, ErrorCode::ResourceLimit);
        m::HttpClient invalidEvent(peer.options());
        checkError([&] { invalidEvent.request("test/invalid-event-id"); }, ErrorCode::ProtocolError);
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    McpHttpTests tests;
    try { tests.initTestCase(); }
    catch (const std::exception& error) { std::cerr << "initTestCase: " << error.what() << '\n'; return 1; }
    catch (...) { std::cerr << "initTestCase: unexpected exception\n"; return 1; }
    runner.run("jsonLifecycleAndToolAdapter", [&] { tests.jsonLifecycleAndToolAdapter(); });
    runner.run("sseReverseRequestsProgressAndConcurrency", [&] { tests.sseReverseRequestsProgressAndConcurrency(); });
    runner.run("resumeWithoutReposting", [&] { tests.resumeWithoutReposting(); });
    runner.run("initializationCanResumeThroughSse", [&] { tests.initializationCanResumeThroughSse(); });
    runner.run("largeRetryDoesNotReconnectEarly", [&] { tests.largeRetryDoesNotReconnectEarly(); });
    runner.run("postHasItsOwnDeadline", [&] { tests.postHasItsOwnDeadline(); });
    runner.run("cancellationTimeoutAndNoReplay", [&] { tests.cancellationTimeoutAndNoReplay(); });
    runner.run("expiredSessionReinitializesWithoutReplayingTools", [&] { tests.expiredSessionReinitializesWithoutReplayingTools(); });
    runner.run("authenticationAndRedirectIsolation", [&] { tests.authenticationAndRedirectIsolation(); });
    runner.run("separateClientsAndNoEventChannel", [&] { tests.separateClientsAndNoEventChannel(); });
    runner.run("tlsRejectsAnUntrustedCertificate", [&] { tests.tlsRejectsAnUntrustedCertificate(); });
    runner.run("invalidInputAndBounds", [&] { tests.invalidInputAndBounds(); });
    return runner.result();
}
