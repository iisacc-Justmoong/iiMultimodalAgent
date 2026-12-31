#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>
#include <memory>

#include <iiMultimodalAgent/mcp/Client.h>

namespace iiMultimodalAgent::mcp {
struct ServerRequestContext {
    std::string sessionId;
    ii::json::Item requestId;
    std::string protocolVersion;
    ii::json::Object clientInfo;
    ii::json::Object clientCapabilities;
    CancellationToken cancellation;
    ProgressCallback progress;
    // Blocking, capability-checked reverse RPC tied to this request's lifetime.
    std::function<ii::json::Object(std::string, ii::json::Object, int)> requestClient;
};
using ServerRequestHandler = std::function<ii::json::Object(const ii::json::Object&, const ServerRequestContext&)>;
using ServerListHandler = std::function<ii::json::Array(const ServerRequestContext&)>;
struct ServerOptions {
    ii::json::Object implementation{{"name", "iiLocalLLM"}, {"version", "0.32.0"}};
    std::string instructions;
    std::vector<std::string> protocolVersions{"2025-11-25", "2025-06-18", "2025-03-26"};
    std::map<std::string, ServerRequestHandler> handlers;
    // tools/list, resources/list, resources/templates/list, prompts/list.
    // The session validates, snapshots and paginates each complete result.
    std::map<std::string, ServerListHandler> lists;
    std::function<void(const std::string& sessionId)> onClosed;
    int initializeTimeoutMs = 10000;
    int requestTimeoutMs = 60000;
    int maxConcurrentRequests = 8;
    int maxQueuedRequests = 32;
    int maxReverseRequests = 8;
    int maxMessageBytes = 8 * 1024 * 1024;
    int maxQueuedBytes = 16 * 1024 * 1024;
    int maxNotifications = 128;
    int maxRequestsPerSession = 100000;
    int listPageSize = 64;
    int maxListItems = 10000;
    int maxListSnapshots = 8;
    int cursorTimeoutMs = 60000;
    // Host control RPCs use a separate bounded pool, so waiting tools cannot
    // starve the very replies that release them. Never advertised as tools.
    std::map<std::string, ServerRequestHandler> controlHandlers;
    int maxConcurrentControlRequests = 2;
    int maxQueuedControlRequests = 16;
    ii::json::Object experimentalCapabilities;
};
struct ServerFrame {
    ii::json::Item message;
    // Transport-owned correlation, never included in the JSON-RPC message.
    // Empty for unsolicited notifications. Reverse RPC inherits its parent's channel.
    std::string channel;
    // A cancelled handler has stopped. message is Undefined for this sideband
    // frame, which must never be serialized as a JSON-RPC message.
    ii::json::Item cancelledRequestId = ii::json::Item{};
};
// One isolated connection. receive()/takeMessages()/notify() are thread-safe.
// Handlers run on a bounded pool and must cooperate with cancellation. Never
// close/destroy the session from its handlers or onClosed callback.
class IIMULTIMODALAGENT_EXPORT ServerSession {
public:
    explicit ServerSession(ServerOptions);
    ~ServerSession();
    ServerSession(const ServerSession&) = delete;
    ServerSession& operator=(const ServerSession&) = delete;
    std::string id() const;
    bool isInitialized() const;
    bool isClosed() const;
    bool isControlMethod(const std::string&) const; // Registered host controls or ping; no permission bypass.
    std::string protocolVersion() const;
    ii::json::Object clientInfo() const;
    ii::json::Object clientCapabilities() const;
    void receive(const ii::json::Object&);
    void receive(const ii::json::Object&, const std::string& channel);
    void receiveBatch(const ii::json::Array&);
    void receiveBatch(const ii::json::Array&, const std::string& channel);
    // Arrays are returned only for negotiated 2025-03-26 batch requests.
    std::vector<ii::json::Item> takeMessages(int waitMs = 0);
    // Alternative consumer of the same output queue for multiplexed transports.
    std::vector<ServerFrame> takeFrames(int waitMs = 0);
    std::vector<ii::json::Object> takeNotifications();
    // Capability and resource-subscription checks apply to outgoing notifications.
    void notify(std::string method, ii::json::Object params = {});
    void requestClose(); // Cancels without joining host callbacks; close() joins.
    void close();
private:
    class Impl;
    std::shared_ptr<Impl> d;
};
// Blocking stdio transport. Currently uses POSIX pipe polling; other transports
// embed ServerSession. stdout is reserved exclusively for JSON-RPC frames.
IIMULTIMODALAGENT_EXPORT void serveStdio(ServerOptions, CancellationToken = {}, int inputFd = 0, int outputFd = 1);
}
