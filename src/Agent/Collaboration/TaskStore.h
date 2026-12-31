#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
struct TaskStoreOptions {
    int maxTasks = 1000;
    int maxTodos = 1000;
    std::int64_t maxBytes = 4 * 1024 * 1024;
    int lockTimeoutMs = 5000; // Also bounds transient Windows atomic-publish sharing failures.
};
struct TaskChange {
    std::string listId;
    std::string operation;
    ii::json::Object before;
    ii::json::Object after;
};
// Called with the list locked, before publication. Throwing rejects the whole
// transaction. Cooperate with cancellation and do not reenter the same store.
using TaskCommitCallback = std::function<void(const TaskChange&, const CancellationToken&)>;
class IIMULTIMODALAGENT_EXPORT TaskStore {
public:
    explicit TaskStore(std::string directory, TaskStoreOptions = {});
    // Lists are host-selected namespaces, never filesystem paths. Independent
    // instances/processes coordinate through one lock and atomic file per list.
    ii::json::Object snapshot(const std::string& listId, const CancellationToken& = {}) const;
    // Permanently retires a host-owned namespace under the same board lock.
    // Removes task contents and prevents stale tools/processes from recreating it.
    void retire(const std::string& listId,const CancellationToken& = {}) const;
    ToolResult execute(const std::string& listId, const std::string& operation, const ii::json::Object& arguments = {},
        const CancellationToken& = {}, const TaskCommitCallback& = {}) const;
private:
    std::string directory_;
    TaskStoreOptions options_;
};
IIMULTIMODALAGENT_EXPORT std::vector<ToolDefinition> taskToolDefinitions(bool deferred = true);
// Empty listId binds each call to ToolContext.sessionId. A supplied listId is
// fixed by the host and cannot be overridden in model/tool arguments.
IIMULTIMODALAGENT_EXPORT std::vector<Tool> taskTools(std::shared_ptr<TaskStore>, std::string listId = {},
    bool deferred = true, TaskCommitCallback = {});
}
