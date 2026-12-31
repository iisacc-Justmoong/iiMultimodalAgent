#pragma once

#include <string>
#include <vector>
#include <cstdint>

#include <iiMultimodalAgent/mcp/HttpServer.h>

namespace iiMultimodalAgent::mcp {
struct LocalApplicationIdentity {
    std::string id;
    std::string name;
    std::string version;
};
struct LocalApplicationEndpoint {
    LocalApplicationIdentity application;
    std::string instanceId;
    std::string serverName;
    std::string endpoint;
    // Same-user credential. Never include this field in logs, tool metadata or API diagnostics.
    std::string bearerToken;
    std::int64_t processId = 0;
};
struct LocalApplicationDiscovery {
    std::vector<LocalApplicationEndpoint> applications;
    ErrorCode error = ErrorCode::None;
    int rejectedRecords = 0;
    int staleRecords = 0;
    bool truncated = false;
};
// IILOCALLLM_APP_ENDPOINTS, otherwise GenericDataLocation/iisacc/AgentEndpoints.
IIMULTIMODALAGENT_EXPORT std::string localApplicationsDirectory();
// POSIX same-user directory, regular private files, numeric loopback HTTP only.
// A missing directory is empty. An unsafe/unreadable directory returns an error
// without using its records. PID liveness is not application/code-signing attestation.
IIMULTIMODALAGENT_EXPORT LocalApplicationDiscovery discoverLocalApplications(
    const std::string& directory, int maxApplications = 32);

struct LocalApplicationServerOptions {
    std::string directory;
    // Authentication is owned by LocalApplicationServer; leave authenticate unset.
    HttpServerOptions http;
};
// Publishes an already-running app, never a command to launch. Desktop POSIX only.
// Lifecycle is serial. Close before destroying the host event loop or tool owners.
class IIMULTIMODALAGENT_EXPORT LocalApplicationServer {
public:
    LocalApplicationServer(LocalApplicationIdentity, ServerOptions,
                           LocalApplicationServerOptions = {});
    ~LocalApplicationServer();
    LocalApplicationServer(const LocalApplicationServer&) = delete;
    LocalApplicationServer& operator=(const LocalApplicationServer&) = delete;
    bool listen();
    std::string errorString() const;
    std::string registrationPath() const;
    std::string serverName() const;
    std::string endpoint() const;
    void close();
private:
    class Impl;
    std::unique_ptr<Impl> d;
};
}
