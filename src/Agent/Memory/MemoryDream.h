#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

#include <iiMultimodalAgent/agent/MemoryContext.h>
#include <iiMultimodalAgent/agent/ProjectMemory.h>
#include <iiMultimodalAgent/agent/SessionHistory.h>

namespace iiMultimodalAgent::agent {
struct MemoryDreamOptions {
    bool automatic = false; // Manual request remains available when automatic scheduling is off.
    std::int64_t minIntervalMs = 24LL*60*60*1000;
    int minSessions = 5;
    int scanIntervalMs = 10*60*1000;
    int maxTurns = 30;
    int timeoutMs = 300000;
    int drainTimeoutMs = 60000;
    int maxInputBytes = 4*1024*1024;
    int maxOutputBytes = 1024*1024;
    int maxToolCallsPerTurn = 64;
    int maxRecords = 128;
    int maxSessions = 16;
    // Worker callbacks, outside locks. Dispatch UI work to the host thread.
    // Do not close/destroy/drain this owner from its callbacks.
    std::function<void(const ii::json::Object&)> progress,completed;
};
// A bounded background consolidation owner. Shares the native memory worker
// with extraction, but uses project-wide time/session gates and a process lock.
// It never appends its conversation or completion summary to parent model input.
class IIMULTIMODALAGENT_EXPORT MemoryDream {
public:
    MemoryDream(std::shared_ptr<ProjectMemory>,std::shared_ptr<SessionHistory>,std::shared_ptr<Model>,
        std::shared_ptr<const PermissionPolicy>,MemoryDreamOptions = {},std::vector<Hook> = {},AgentHookExecutor = {});
    ~MemoryDream();
    MemoryDream(const MemoryDream&) = delete;
    MemoryDream& operator=(const MemoryDream&) = delete;
    bool automatic() const;
    ii::json::Object offer(MemoryContext);
    ii::json::Object request(const std::string& sessionId); // Latest retained parent; bypasses gates, never the process lock.
    ii::json::Object status(const std::string& sessionId,int offset=0,int limit=8) const;
    ii::json::Object cancel(const std::string& sessionId);
    bool drain(int timeoutMs,const std::string& sessionId={},const CancellationToken& = {}) const;
    void forget(const std::string& sessionId);
    void close();
private:
    class Impl;
    std::unique_ptr<Impl> d;
};
}
