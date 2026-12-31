#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <memory>

#include <iiMultimodalAgent/agent/MemoryContext.h>
#include <iiMultimodalAgent/agent/ProjectMemory.h>
namespace iiMultimodalAgent::agent::detail {
struct FrozenMemoryContext:MemoryContext {
    std::function<void(const ToolContext&)> inheritReads,clearReads;
};
struct MemoryWorkerOptions {
    std::string activity="memory-extraction";
    bool history=false;
    int maxTurns=5,timeoutMs=60000,maxInputBytes=4*1024*1024,maxOutputBytes=1024*1024,maxToolCallsPerTurn=64;
    std::vector<Hook> hooks;AgentHookExecutor hookAgent;
    std::function<void(const ii::json::Object&)> progress;
    // Nonempty host feedback continues the same bounded worker conversation.
    std::function<std::string(const CancellationToken&)> completionCheck;
};
std::ptrdiff_t memoryContextBytes(const ModelRequest&);
std::shared_ptr<const FrozenMemoryContext> freezeMemoryContext(MemoryContext,const ProjectMemory&,int maxInputBytes);
ii::json::Object runMemoryWorker(const FrozenMemoryContext&,std::shared_ptr<ProjectMemory>,std::shared_ptr<Model>,
    std::shared_ptr<const PermissionPolicy>,const MemoryWorkerOptions&,const CancellationToken&,const std::string& jobId,
    const std::function<Message(const std::string&,const CancellationToken&)>& instruction);
}
