#include "NativeFixture.h"
#include <iiJson/Document.h>
#include <string>
#include <iiMultimodalAgent/mcp/HttpServer.h>
#include <chrono>
#include <iostream>
#include <mutex>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace m = iiMultimodalAgent::mcp;
using namespace std::chrono_literals;
int main(int argc, char** argv) {
    
    try {
        const auto config = argc > 1 ? ii::json::read_document(argv[1]).value_or(ii::json::Item{}).object() : ii::json::Object{};
        m::HttpServerOptions http;
        auto option = [&](const char* name, int& target) { if (config.contains(name)) target = config[name].int32(); };
        option("maxSessions", http.maxSessions); option("maxStreams", http.maxStreams);
        option("maxControlStreams", http.maxControlStreams);
        option("maxHistoryEvents", http.maxHistoryEvents); option("maxHistoryBytes", http.maxHistoryBytes);
        option("maxStreamsPerSession", http.maxStreamsPerSession); option("streamRetentionMs", http.streamRetentionMs);
        option("sessionIdleTimeoutMs", http.sessionIdleTimeoutMs); option("maxRequestBytes", http.maxRequestBytes);
        http.allowedOrigins = {"https://fixture.example"}; http.heartbeatMs = 100;
        http.authenticate = [](const std::string& token) {
            if (token == "provider-error") throw std::runtime_error("sensitive-fixture-provider-error");
            return token == "alpha-fixture" ? std::string("alpha") : token == "beta-fixture" ? std::string("beta") : std::string{};
        };
        std::mutex mutex; ii::json::Object calls; m::HttpServer* exposed = nullptr;
        m::HttpServer server([&](const std::string& principal) {
            m::ServerOptions o; o.requestTimeoutMs = 3000;
            o.handlers["test/echo"] = [principal](const auto& p, const auto& c) {
                return ii::json::Object{{"value", p}, {"principal", principal}, {"session", c.sessionId}};
            };
            o.handlers["test/stats"] = [&](const auto&, const auto&) { std::lock_guard lock(mutex); return calls; };
            o.handlers["test/delay"] = [&](const auto& p, const auto& c) {
                { std::lock_guard lock(mutex); const auto label = p["label"].text(); calls[label] = calls[label].int32() + 1; }
                c.progress({{"progress", 1}});
                const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(p["milliseconds"].int32(150));
                while (std::chrono::steady_clock::now() < end) { c.cancellation.throwIfCancelled(); std::this_thread::sleep_for(1ms); }
                c.progress({{"progress", 2}}); return ii::json::Object{{"label", p["label"]}};
            };
            o.handlers["test/wait"] = [](const auto&, const auto& c) {
                c.progress({{"progress", 1}});
                while (!c.cancellation.isCancelled()) std::this_thread::sleep_for(1ms);
                c.cancellation.throwIfCancelled(); return ii::json::Object{};
            };
            o.controlHandlers["test/controlWait"] = o.handlers["test/wait"];
            o.controlHandlers["test/controlDelay"] = o.handlers["test/delay"];
            o.handlers["test/reverse"] = [](const auto&, const auto& c) { return c.requestClient("ping", {}, 2000); };
            o.handlers["test/notify"] = [&](const auto&, const auto& c) {
                exposed->notify(c.sessionId, "notifications/tools/list_changed"); return ii::json::Object{};
            };
            o.lists["tools/list"] = [](const auto&) { return ii::json::Array{}; };
            o.handlers["tools/call"] = [](const auto&, const auto&) { return ii::json::Object{{"content", ii::json::Array{}}}; };
            return o;
        }, http);
        exposed = &server;
        if (!server.listen()) throw std::runtime_error(server.errorString());
        std::cout << ii::json::serialize(ii::json::Object{{"endpoint", server.endpoint()}}).data() << std::endl;
        std::string line; std::getline(std::cin, line); server.close(); return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
