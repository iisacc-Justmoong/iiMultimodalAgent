#pragma once

#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>

#include <iiMultimodalAgent/mcp/Server.h>

namespace iiMultimodalAgent::mcp {
struct HttpServerOptions {
    // Required host-owned authentication. Return a stable principal, empty to
    // reject, or throw on provider failure. Called for every HTTP exchange.
    std::function<std::string(const std::string& bearerToken)> authenticate;
    std::vector<std::string> allowedOrigins;
    int maxSessions = 32;
    int maxStreams = 64;
    int maxStreamsPerSession = 64;
    int maxQueuedConnections = 64;
    int maxRequestBytes = 8 * 1024 * 1024;
    int maxHistoryBytes = 16 * 1024 * 1024;
    int maxHistoryEvents = 1024;
    int maxNotifications = 128;
    int sessionIdleTimeoutMs = 600000;
    int streamRetentionMs = 60000;
    int readTimeoutMs = 5000;
    int writeTimeoutMs = 5000;
    int heartbeatMs = 15000;
    int retryMs = 1000;
    int maxControlStreams = 4; // Separate global active and per-session retained control-stream limits.
};
struct HttpServerNotification {
    std::string sessionId;
    std::string principal;
    ii::json::Object message;
};
using HttpServerFactory = std::function<ServerOptions(const std::string& principal)>;
// Authenticated 2025 Streamable HTTP on 127.0.0.1/mcp. The factory scopes
// tools/policy/engines to a trusted principal; sessions are separately isolated.
// listen/close/port/endpoint/errorString are serial lifecycle operations.
// Never close/destroy from authentication, factory, tool or onClosed callbacks.
class IIMULTIMODALAGENT_EXPORT HttpServer {
public:
    HttpServer(HttpServerFactory, HttpServerOptions);
    ~HttpServer();
    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;
    bool listen(std::uint16_t port = 0);
    std::uint16_t port() const;
    std::string endpoint() const;
    std::string errorString() const;
    void close();
    std::vector<std::string> sessionIds(const std::string& principal = {}) const;
    void notify(const std::string& sessionId, std::string method, ii::json::Object params = {});
    std::vector<HttpServerNotification> takeNotifications();
private:
    class Impl;
    std::unique_ptr<Impl> d;
};
}
