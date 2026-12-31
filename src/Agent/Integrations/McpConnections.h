#pragma once

#include <iiSDKCore/Process/Process.h>

#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <memory>

#include <iiMultimodalAgent/agent/McpTools.h>

namespace iiMultimodalAgent::agent {
struct McpConnectionOptions {
    std::string workingDirectory;
    // Host-authorized files, in increasing priority. Later entries replace whole
    // server definitions. They are reread only by explicit reload().
    std::vector<std::string> configFiles;
    // Host-resolved definitions (for example an installed plugin snapshot).
    // Files have higher priority. Values are never exposed by status().
    ii::json::Object inlineServers;
    // Additional interpolation values scoped to one host-configured server.
    // Expansion is one pass, so a replacement path cannot introduce a variable.
    std::map<std::string, std::map<std::string, std::string>> serverVariables;
    std::set<std::string> normalizedNameServers; // Explicit plugin naming convention; other servers retain SDK names.
    // Optional private same-user registry of running app HTTP endpoints. Refreshed
    // automatically; it cannot supply commands, arguments, environment or remote URLs.
    std::string localApplicationsDirectory;
    ii::process::Environment environment = ii::process::current_environment().value_or(ii::process::Environment{});
    mcp::ClientLimits limits;
    int refreshIntervalMs = 250; // 0: host drives refresh explicitly.
    int retryDelayMs = 1000;
    int maxServers = 32;
    bool deferTools = true;
    bool trustAnnotations = false;
    bool allowInsecureHttp = false;
    // Host callbacks, never populated by configuration JSON. Do not re-enter
    // reload/refresh/close from these callbacks; cooperate with cancellation.
    std::function<mcp::ClientOptions(const std::string& server)> clientOptions;
    std::function<std::string(const std::string& server)> bearerToken;
};
// Blocking construction/reload/close: use outside the application UI thread.
// Owns its registered names exclusively. Registry snapshots retain handlers, but
// replaced/removed connections are closed so stale calls cannot use revoked peers.
class IIMULTIMODALAGENT_EXPORT McpConnections {
public:
    McpConnections(std::shared_ptr<ToolRegistry>, McpConnectionOptions);
    ~McpConnections();
    McpConnections(const McpConnections&) = delete;
    McpConnections& operator=(const McpConnections&) = delete;
    void reload(CancellationToken = {});
    void refresh(CancellationToken = {});
    // Failure diagnostics include the last attempted phase and its elapsed time;
    // local RPC deadlines also include RequestTimeoutError fields. Cleared on
    // successful recovery. Omit configuration values, instructions and error text.
    ii::json::Array status() const;
    // Remote notification payloads are untrusted data and are not diagnostics.
    std::vector<ii::json::Object> takeNotifications();
    std::shared_ptr<mcp::Client> client(const std::string& server) const;
    void close();
private:
    class Impl;
    std::unique_ptr<Impl> d;
};
}
