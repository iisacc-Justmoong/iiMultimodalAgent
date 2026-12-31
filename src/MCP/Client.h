#pragma once

#include <iiSDKCore/Process/Process.h>

#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

#include <iiMultimodalAgent/Inference.h>
#include <map>

namespace iiMultimodalAgent::mcp {
class IIMULTIMODALAGENT_EXPORT RpcError : public Error {
public:
    RpcError(int code, const std::string& message, ii::json::Item data = {});
    int rpcCode() const noexcept { return code_; }
    ii::json::Item data() const { return data_; }
private:
    int code_;
    ii::json::Item data_;
};
// A locally enforced RPC deadline. Submission means transport acceptance, not
// peer receipt or execution. Times exclude process startup and shutdown.
class IIMULTIMODALAGENT_EXPORT RequestTimeoutError : public Error {
public:
    RequestTimeoutError(std::string method, int timeoutMs, std::int64_t elapsedMs, bool submitted);
    std::string method() const { return method_; }
    int timeoutMs() const noexcept { return timeoutMs_; }
    std::int64_t elapsedMs() const noexcept { return elapsedMs_; }
    bool submitted() const noexcept { return submitted_; }
private:
    std::string method_;
    int timeoutMs_;
    std::int64_t elapsedMs_;
    bool submitted_;
};
using ProgressCallback = std::function<void(const ii::json::Object&)>;
using RequestHandler = std::function<ii::json::Object(const ii::json::Object&, const CancellationToken&)>;
struct ClientLimits {
    int initializeTimeoutMs = 10000;
    int requestTimeoutMs = 60000;
    int shutdownTimeoutMs = 500;
    int maxPendingRequests = 128;
    int maxServerRequests = 4;
    int maxMessageBytes = 8 * 1024 * 1024;
    int maxQueuedBytes = 16 * 1024 * 1024;
    int maxNotificationCount = 128;
    int maxListItems = 10000;
};
struct StdioOptions : ClientLimits {
    std::string program;
    std::vector<std::string> arguments;
    std::string workingDirectory;
    ii::process::Environment environment = ii::process::current_environment().value_or(ii::process::Environment{});
    int maxStderrBytes = 65536;
};
namespace detail { class ClientTransport; }
struct ClientOptions {
    ii::json::Object implementation{{"name", "iiLocalLLM"}, {"version", "0.32.0"}};
    std::vector<std::string> protocolVersions{"2025-11-25", "2025-06-18", "2025-03-26"};
    ii::json::Array roots;
    // Optional host-owned handlers. Capability objects must match the handlers.
    ii::json::Object capabilities;
    std::map<std::string, RequestHandler> requestHandlers;
};
// Blocking C++ API with one dedicated transport I/O thread. Calls may run concurrently.
// Construction negotiates initialize -> notifications/initialized. Never construct,
// request or destroy on an application UI thread. Requests are never auto-replayed.
class IIMULTIMODALAGENT_EXPORT Client {
public:
    virtual ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    ii::json::Object serverInfo() const;
    ii::json::Object serverCapabilities() const;
    std::string protocolVersion() const;
    std::string instructions() const;
    bool isConnected() const;
    // Terminal shutdown, unlike temporary HTTP session reinitialization.
    bool isClosed() const;
    std::string stderrTail() const;
    std::uint64_t connectionGeneration() const;
    // Notifications are data for the host; they never execute agent instructions.
    std::vector<ii::json::Object> takeNotifications();
    void setRoots(ii::json::Array);
    void close();
    ii::json::Object request(std::string method, ii::json::Object params = {},
        CancellationToken = {}, ProgressCallback = {}, int timeoutMs = 0, std::uint64_t expectedGeneration = 0);
    void notify(std::string method, ii::json::Object params = {});
    ii::json::Array listTools(CancellationToken = {});
    ii::json::Object callTool(const std::string& name, ii::json::Object arguments,
        CancellationToken = {}, ProgressCallback = {}, std::uint64_t expectedGeneration = 0);
    ii::json::Array listResources(CancellationToken = {});
    ii::json::Array listResourceTemplates(CancellationToken = {});
    ii::json::Object readResource(const std::string& uri, CancellationToken = {});
    void subscribeResource(const std::string& uri, CancellationToken = {});
    void unsubscribeResource(const std::string& uri, CancellationToken = {});
    ii::json::Array listPrompts(CancellationToken = {});
    ii::json::Object getPrompt(const std::string& name, ii::json::Object arguments = {}, CancellationToken = {});
protected:
    Client(std::unique_ptr<detail::ClientTransport>, ClientLimits, ClientOptions);
private:
    class Impl;
    std::shared_ptr<Impl> d;
    ii::json::Array list(const std::string& capability, const std::string& method, const std::string& field, CancellationToken);
    void requireCapability(const std::string&) const;
};
class IIMULTIMODALAGENT_EXPORT StdioClient final : public Client {
public:
    explicit StdioClient(StdioOptions, ClientOptions = {});
};
}
