#pragma once

#include <string>
#include <map>

#include <iiMultimodalAgent/mcp/Client.h>

namespace iiMultimodalAgent::mcp {
class IIMULTIMODALAGENT_EXPORT HttpError : public Error {
public:
    HttpError(int statusCode, std::string wwwAuthenticate = {});
    int statusCode() const noexcept { return status_; }
    std::string wwwAuthenticate() const { return challenge_; }
private:
    int status_;
    std::string challenge_;
};
struct HttpOptions : ClientLimits {
    std::string endpoint;
    std::map<std::string, std::string> headers;
    // Host-owned credentials, read afresh for each HTTP exchange on the I/O thread.
    // Must return promptly; OAuth discovery/interactive flows belong to the host.
    std::function<std::string()> bearerToken;
    bool allowInsecureHttp = false; // HTTP loopback is always allowed.
    bool listenForNotifications = true;
    int reconnectDelayMs = 1000;
    int maxReconnectAttempts = 8;
};
// Streamable HTTP for negotiated 2025 revisions. TLS verifies peers; redirects
// and automatic POST replay are disabled. SSE resumes through GET only.
// A session 404 fails outstanding requests and negotiates a new session.
class IIMULTIMODALAGENT_EXPORT HttpClient final : public Client {
public:
    explicit HttpClient(HttpOptions, ClientOptions = {});
};
}
