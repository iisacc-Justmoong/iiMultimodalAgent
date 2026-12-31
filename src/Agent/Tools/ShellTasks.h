#pragma once
#include <iiJson/Document.h>
#include <string>
#include <cstdint>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
struct ShellTaskOptions {
    int maxConcurrent = 8;
    int maxRecords = 1000;
    std::int64_t maxOutputBytes = 8 * 1024 * 1024;
    int maxRuntimeMs = 24 * 60 * 60 * 1000;
};
// Host-owned execution store. Last-owner destruction stops and joins all its
// workers. A successful start transfers lifetime away from the caller's token.
class IIMULTIMODALAGENT_EXPORT ShellTasks {
public:
    ShellTasks(std::string workspace, std::string stateDirectory, ShellTaskOptions = {});
    ~ShellTasks();
    ShellTasks(const ShellTasks&) = delete;
    ShellTasks& operator=(const ShellTasks&) = delete;
    std::string workspace() const;
    ii::json::Object start(const ToolContext&, std::string command, std::string description = {}, int timeoutMs = 3600000);
    ii::json::Object output(const std::string& sessionId, const std::string& taskId, bool block = true, int timeoutMs = 30000,
        std::int64_t offset = 0, int limitBytes = 24576, const CancellationToken& = {}) const;
    ii::json::Object stop(const std::string& sessionId, const std::string& taskId, const CancellationToken& = {});
    ii::json::Array list(const std::string& sessionId, int offset = 0, int limit = 100) const;
    // Trusted host lifecycle action. Keeps processes, output paths and IDs;
    // atomically transfers this owner's background records to another session.
    ii::json::Array transferSession(const std::string& from,const std::string& to,const CancellationToken& = {});
    bool ownsOutput(const std::string& sessionId, const std::string& path) const;
    bool containsStatePath(const std::string& path) const;
    void close();
private:
    class Impl;
    std::unique_ptr<Impl> d;
};
IIMULTIMODALAGENT_EXPORT void registerShellTaskControls(ToolRegistry&, std::shared_ptr<ShellTasks>, bool deferred = true);
}
