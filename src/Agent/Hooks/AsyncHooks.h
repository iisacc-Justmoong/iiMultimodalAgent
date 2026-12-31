#pragma once
#include <iiJson/Document.h>
#include <string>

#include <iiMultimodalAgent/Inference.h>
#include <functional>

namespace iiMultimodalAgent::agent {
class CommandHooks;
// Host-owned command-hook lifetime and bounded completion records. Completion
// runs on the process worker, outside this scope's lock. It must not close this
// scope or destroy its CommandHooks owner. Model/wire data cannot supply it.
class IIMULTIMODALAGENT_EXPORT AsyncHookScope {
public:
    explicit AsyncHookScope(std::function<void(const ii::json::Object&)> completion = {}, int maxRecords = 128);
    ~AsyncHookScope();
    AsyncHookScope(const AsyncHookScope&) = delete;
    AsyncHookScope& operator=(const AsyncHookScope&) = delete;
    ii::json::Array status(const std::string& sessionId = {}) const;
    ii::json::Array takeCompleted(const std::string& sessionId = {});
    int cancel(const std::string& hookId = {}); // Empty cancels every currently running command in this scope.
    void close(); // Reject new work, cancel processes, wait for cleanup and completion callbacks.
private:
    friend class CommandHooks;
    void attach(const std::string&,const ii::json::Object&,const CancellationToken&);
    void background(const std::string&,int asyncTimeoutMs);
    void finish(const std::string&,ii::json::Object);
    class Impl;
    std::unique_ptr<Impl> d;
};
}
