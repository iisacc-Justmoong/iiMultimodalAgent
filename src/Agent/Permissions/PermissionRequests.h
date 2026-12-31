#pragma once
#include <iiSDKCore/Runtime/Callbacks.h>


#include <iiJson/Document.h>
#include <string>
#include <cstdint>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>
#include <functional>
#include <optional>

namespace iiMultimodalAgent::agent {
struct PermissionRequestsOptions {
    int timeoutMs = 120000;
    int maxPending = 64;
    int maxHistory = 512;
    int maxRequestBytes = 1024 * 1024;
    int maxPendingBytes = 8 * 1024 * 1024;
};
// One trusted approval channel. API clients and MCP connections receive separate
// instances. It never executes tools or applies policy updates itself.
class IIMULTIMODALAGENT_EXPORT PermissionRequests final {
    struct Entry;
    struct Impl;
public:
    struct Ticket {
        ii::json::Object request;
    private:
        friend class PermissionRequests;
        std::shared_ptr<Entry> entry;
    };
    explicit PermissionRequests(PermissionRequestsOptions = {});
    ~PermissionRequests();
    PermissionRequests(const PermissionRequests&) = delete;
    PermissionRequests& operator=(const PermissionRequests&) = delete;
    Ticket begin(const ToolCall&, const PermissionDecision&, const ToolContext&, const ii::json::Object& preview = {});
    PermissionResponse wait(const Ticket&, const CancellationToken& = {}, ii::json::Object* resolution = nullptr);
    ii::json::Object pending(std::int64_t after = 0, int limit = 32, int maxBytes = 4 * 1024 * 1024);
    // Query just one changed request. Notifications are queued to context's
    // thread and automatically disconnected when that context is destroyed.
    std::optional<ii::json::Object> pendingRequest(const std::string& requestId);
    // The returned lease owns the subscription. Its destruction or retiring
    // the receiver drops queued callbacks, including already posted work.
    [[nodiscard]] std::shared_ptr<void> observe(ii::runtime::CallbackScope& context, std::function<void(const std::string&)> changed);
    // Acknowledges a decision, not tool completion. Identical retries are
    // idempotent while retained; conflicting retries never replace the winner.
    ii::json::Object respond(const std::string& requestId, const ii::json::Object& decision);
    void dismiss(const Ticket&, const std::string& reason = "Permission request cancelled");
    void close();
private:
    friend class ToolRunner;
    bool settle(const Ticket&, const PermissionResponse&, const std::string& source);
    std::shared_ptr<Impl> d;
};
}
