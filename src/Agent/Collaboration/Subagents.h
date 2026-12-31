#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>
#include <memory>

#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/AgentProfiles.h>

namespace iiMultimodalAgent::agent {
struct SubagentOptions {
    std::string workingDirectory;
    std::string stateDirectory; // Private, disjoint from workingDirectory.
    std::vector<SubagentDefinition> definitions; // Empty supplies general-purpose when profiles are disabled.
    std::vector<std::string> allowedModels; // Additional model overrides authorized by the host.
    GenerationOptions generation;
    int maxConcurrent = 4;
    int maxRecords = 1024;
    int maxTurns = 32;
    int maxRuntimeMs = 300000;
    bool completionNotifications = true;
    bool deduplicateRequests = true; // Same new-child request in one parent run reuses its execution.
    AgentProfileOptions profiles{false}; // Embedded hosts opt in to file discovery.
    std::map<std::string, std::string> modelAliases; // Host-authorized alias -> actual local model URI.
};
// Orchestration layer above Engine. Parent Engine receives tools() through
// EngineOptions through attach(); child engines do not receive delegation tools.
// Last-owner destruction cancels and joins accepted workers. Never close or
// destroy this object from a child model/tool/progress callback.
class IIMULTIMODALAGENT_EXPORT Subagents {
public:
    Subagents(std::shared_ptr<Model>, std::shared_ptr<ToolRegistry>,
        std::shared_ptr<const PermissionPolicy>, EngineOptions parentOptions, SubagentOptions);
    ~Subagents();
    Subagents(const Subagents&) = delete;
    Subagents& operator=(const Subagents&) = delete;
    ToolResult run(const ToolContext&, const ii::json::Object&);
    SkillForkResult runSkill(const SkillForkRequest&, const ToolContext&);
    ii::json::Object output(const std::string& parentSessionId, const std::string& agentId,
        bool block = false, int timeoutMs = 30000, const CancellationToken& = {}) const;
    ii::json::Object stop(const std::string& parentSessionId, const std::string& agentId, const CancellationToken& = {});
    ii::json::Array list(const std::string& parentSessionId) const;
    // Trusted lifecycle operation. Running/completed background children retain
    // their IDs, execution and transcripts. Pending completion input follows.
    // Ownership commits before notification migration; failures can be retried.
    ii::json::Array transferSession(const std::string& from,const std::string& to,const CancellationToken& = {});
    AgentProfileCatalog profiles(const CancellationToken& = {}) const;
    // Captures this object through shared ownership. The registry passed to the
    // constructor must not contain these tools (avoids recursive ownership).
    static std::vector<Tool> tools(std::shared_ptr<Subagents>);
    // Installs static state controls and a live Agent definition provider.
    // Call after constructing the owner, before constructing its parent Engine.
    static void attach(EngineOptions&, std::shared_ptr<Subagents>);
    void close();
private:
    class Impl;
    std::unique_ptr<Impl> d;
    static std::vector<Tool> makeTools(std::shared_ptr<Subagents>, bool includeAgent);
    ToolResult runImpl(const ToolContext&, const ii::json::Object&, const SkillForkRequest*, RunResult*);
};
}
