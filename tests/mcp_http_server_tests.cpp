#include "NativeFixture.h"
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <iiMultimodalAgent/mcp/HttpServer.h>
#include <iiMultimodalAgent/mcp/HttpClient.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <chrono>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
using namespace std::chrono_literals;
namespace m = iiMultimodalAgent::mcp;
namespace {
m::HttpServerOptions transportOptions() {
    m::HttpServerOptions options;
    options.authenticate = [](const std::string& token) {
        return token == "alpha-fixture-credential" ? std::string("alpha")
            : token == "beta-fixture-credential" ? std::string("beta") : std::string{};
    };
    return options;
}
m::ServerOptions protocolOptions(const std::string& principal) {
    m::ServerOptions options; options.requestTimeoutMs = 3000;
    options.lists["tools/list"] = [](const auto&) {
        return ii::json::Array{ii::json::Object{{"name", "echo"}, {"inputSchema", ii::json::Object{{"type", "object"}}}}};
    };
    options.handlers["tools/call"] = [](const auto& p, const auto&) {
        return ii::json::Object{{"content", ii::json::Array{ii::json::Object{{"type", "text"}, {"text", p["arguments"].object()["value"]}}}}};
    };
    options.handlers["test/identity"] = [principal](const auto&, const auto& context) {
        return ii::json::Object{{"principal", principal}, {"session", context.sessionId}};
    };
    options.handlers["test/reverse"] = [](const auto& p, const auto& context) {
        context.progress({{"progress", 1}});
        const auto result = context.requestClient("sampling/createMessage", p, 2000);
        context.progress({{"progress", 2}});
        return result;
    };
    return options;
}
m::HttpOptions clientOptions(const m::HttpServer& server, std::string credential = "alpha-fixture-credential") {
    m::HttpOptions options; options.endpoint = server.endpoint(); options.requestTimeoutMs = 3000;
    options.bearerToken = [credential] { return credential; }; return options;
}
}
class McpHttpServerTests {
public:
    void registeredControlsHaveCapacityWhenNormalStreamsAndRetentionAreFull() {
        std::atomic_bool entered=false,released=false;
        auto http=transportOptions();http.maxStreams=2;http.maxStreamsPerSession=2;
        m::HttpServer server([&](const std::string& principal) {
            auto options=protocolOptions(principal);options.maxConcurrentRequests=1;options.maxQueuedRequests=0;
            options.handlers["test/wait"]=[&](const auto&,const auto& context) {
                entered=true;while(!released&&!context.cancellation.isCancelled())std::this_thread::sleep_for(1ms);
                context.cancellation.throwIfCancelled();return ii::json::Object{{"released",true}};
            };
            options.controlHandlers["test/status"]=[&](const auto&,const auto&){return ii::json::Object{{"entered",entered.load()}};};
            options.controlHandlers["test/release"]=[&](const auto&,const auto&){released=true;return ii::json::Object{};};
            return options;
        },http);CTEST_CHECK(server.listen());m::HttpClient client(clientOptions(server));
        CTEST_WAIT_DEFAULT(!server.sessionIds("alpha").empty());
        const auto sessionId=server.sessionIds("alpha").at(0);CTEST_CHECK(!sessionId.empty());
        server.notify(sessionId,"notifications/tools/list_changed");
        bool notified=false;CTEST_WAIT_DEFAULT((notified|=!client.takeNotifications().empty()));
        auto waiting=std::async(std::launch::async,[&]{return client.request("test/wait");});
        struct Release {std::atomic_bool& value;~Release(){value=true;}} cleanup{released};CTEST_WAIT_DEFAULT(entered.load());
        try {CTEST_CHECK(client.request("test/status")["entered"].flag());client.request("test/release");}
        catch(const Error& error){agent_ctest::fail(__FILE__, __LINE__, (std::string("Permission control failed at stream capacity: ")+error.what()).c_str());}
        CTEST_CHECK(waiting.get()["released"].flag());
    }
    void authenticatedSessionsAndNotifications() {
        m::HttpServer server(protocolOptions, transportOptions()); CTEST_CHECK(server.listen());
        m::HttpClient first(clientOptions(server)), second(clientOptions(server, "beta-fixture-credential"));
        CTEST_COMPARE(first.request("test/identity")["principal"].text(), "alpha");
        CTEST_COMPARE(second.request("test/identity")["principal"].text(), "beta");
        CTEST_CHECK(first.request("test/identity")["session"] != second.request("test/identity")["session"]);
        CTEST_COMPARE(first.listTools().size(), 1);
        CTEST_COMPARE(first.callTool("echo", {{"value", "HTTP 앱"}})["content"].array()[0].object()["text"].text(), "HTTP 앱");
        const auto ids = server.sessionIds("alpha"); CTEST_COMPARE(ids.size(), 1);
        server.notify(ids.front(), "notifications/tools/list_changed");
        std::vector<ii::json::Object> received;
        CTEST_WAIT_DEFAULT(([&] { received.append_range(first.takeNotifications()); return !received.empty(); })());
        CTEST_COMPARE(received.front()["method"].text(), "notifications/tools/list_changed");
        CTEST_CHECK(second.takeNotifications().empty());
        first.setRoots({ii::json::Object{{"uri", "file:///fixture"}}});
        std::vector<m::HttpServerNotification> notifications;
        CTEST_WAIT_DEFAULT(([&] { notifications.append_range(server.takeNotifications()); return !notifications.empty(); })());
        CTEST_COMPARE(notifications.front().principal, "alpha");
        CTEST_COMPARE(notifications.front().message["method"].text(), "notifications/roots/list_changed");
        first.close(); CTEST_WAIT_DEFAULT(server.sessionIds("alpha").empty());
        CTEST_COMPARE(second.request("test/identity")["principal"].text(), "beta");
    }
    void concurrentReverseRequestsStayOnTheirOriginalStreams() {
        // Eight reverse handlers issue ping concurrently. This routing test
        // needs eight control slots; overload behavior has separate coverage.
        auto transport=transportOptions();transport.maxControlStreams=8;
        m::HttpServer server(protocolOptions, transport); CTEST_CHECK(server.listen());
        m::HttpClient* connected = nullptr;
        m::ClientOptions host; host.capabilities = {{"sampling", ii::json::Object{}}};
        host.requestHandlers["sampling/createMessage"] = [&](const ii::json::Object& p, const auto&) {
            connected->request("ping"); return ii::json::Object{{"value", p["value"]}};
        };
        auto options = clientOptions(server); options.maxServerRequests = 8;
        m::HttpClient client(options, host); connected = &client;
        std::vector<std::future<ii::json::Object>> results;
        for (int n = 0; n < 8; ++n) results.push_back(std::async(std::launch::async, [&, n] {
            int progress = 0;
            auto result = client.request("test/reverse", {{"value", n}}, {}, [&](const auto&) { ++progress; });
            if (progress != 2) throw std::runtime_error("Progress escaped its original request stream");
            return result;
        }));
        for (int n = 0; n < 8; ++n) CTEST_COMPARE(results[n].get()["value"].int32(), n);
    }
    void streamCapacityKeepsCancellationAvailable() {
        std::atomic_bool stopped = false;
        auto http = transportOptions(); http.maxStreams = 2;
        m::HttpServer server([&](const std::string& principal) {
            auto options = protocolOptions(principal);
            options.handlers["test/wait"] = [&](const auto&, const auto& context) {
                context.progress({{"progress", 1}});
                while (!context.cancellation.isCancelled()) std::this_thread::sleep_for(1ms);
                stopped = true; context.cancellation.throwIfCancelled(); return ii::json::Object{};
            }; return options;
        }, http); CTEST_CHECK(server.listen());
        m::HttpClient client(clientOptions(server)); CancellationToken token;
        CTEST_WAIT_DEFAULT(!server.sessionIds("alpha").empty());
        server.notify(server.sessionIds("alpha").front(), "notifications/tools/list_changed");
        bool notified = false;
        CTEST_WAIT_DEFAULT((notified |= !client.takeNotifications().empty())); // The background GET occupies the first slot.
        std::promise<void> started; auto ready = started.get_future();
        auto pending = std::async(std::launch::async, [&] {
            try { client.request("test/wait", {}, token, [&](const auto&) { started.set_value(); }); return ErrorCode::ProtocolError; }
            catch (const Error& error) { return error.code(); }
        });
        CTEST_CHECK(ready.wait_for(2s) == std::future_status::ready);
        try { client.request("test/identity"); agent_ctest::fail(__FILE__, __LINE__, "Expected a full stream capacity"); }
        catch (const m::HttpError& error) { CTEST_COMPARE(error.statusCode(), 429); }
        token.cancel(); CTEST_COMPARE(pending.get(), ErrorCode::Cancelled); CTEST_WAIT_DEFAULT(stopped.load());
        CTEST_COMPARE(client.request("test/identity")["principal"].text(), "alpha");
    }
    void shutdownAndRelistenJoinCallbacksWithoutHoldingTheSessionMap() {
        std::atomic_int closed = 0;
        m::HttpServer* exposed = nullptr;
        m::HttpServer server([&](const std::string& principal) {
            auto options = protocolOptions(principal);
            options.onClosed = [&](const auto&) { exposed->sessionIds(); ++closed; };
            return options;
        }, transportOptions());
        exposed = &server;
        m::HttpServer occupied(protocolOptions, transportOptions()); CTEST_CHECK(occupied.listen());
        CTEST_CHECK(!server.listen(occupied.port()));
        for (int n = 0; n < 8; ++n) { CTEST_CHECK(server.listen()); server.close(); }
        for (int n = 0; n < 3; ++n) {
            CTEST_CHECK(server.listen());
            auto options = clientOptions(server); options.listenForNotifications = false;
            m::HttpClient client(options);
            CTEST_COMPARE(client.request("test/identity")["principal"].text(), "alpha");
            server.close(); client.close();
            CTEST_COMPARE(closed.load(), n + 1); CTEST_CHECK(server.sessionIds().empty()); CTEST_COMPARE(server.port(), 0);
        }
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    McpHttpServerTests tests;
    runner.run("registeredControlsHaveCapacityWhenNormalStreamsAndRetentionAreFull", [&] { tests.registeredControlsHaveCapacityWhenNormalStreamsAndRetentionAreFull(); });
    runner.run("authenticatedSessionsAndNotifications", [&] { tests.authenticatedSessionsAndNotifications(); });
    runner.run("concurrentReverseRequestsStayOnTheirOriginalStreams", [&] { tests.concurrentReverseRequestsStayOnTheirOriginalStreams(); });
    runner.run("streamCapacityKeepsCancellationAvailable", [&] { tests.streamCapacityKeepsCancellationAvailable(); });
    runner.run("shutdownAndRelistenJoinCallbacksWithoutHoldingTheSessionMap", [&] { tests.shutdownAndRelistenJoinCallbacksWithoutHoldingTheSessionMap(); });
    return runner.result();
}
