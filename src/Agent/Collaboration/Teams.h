#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>
#include <memory>

#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/AgentProfiles.h>

namespace iiMultimodalAgent::agent {
struct TeamsOptions {
    std::string workingDirectory;
    std::vector<SubagentDefinition> definitions;
    AgentProfileOptions profiles{false};
    std::vector<std::string> allowedModels;
    std::map<std::string, std::string> modelAliases;
    GenerationOptions generation;
    int maxTeams = 32;
    int maxMembers = 32; // Retained members across all teams in this coordinator.
    int maxTurns = 32;
    int maxRuntimeMs = 300000;
    int maxRunsPerMember = 64;
    int maxMailboxMessages = 256;
    bool autoClaimTasks = true; // Coordinate pending, unowned, unblocked tasks at startup and while idle.
};

// Orchestration above Engine. State lives in parentOptions.sessionsDirectory/teams;
// members use independent conversations, shared task namespaces and the host model.
// Keep this owner alive until the parent Engine is closed. close() cancels and joins
// accepted workers; never call close/destroy from a member model or tool callback.
class IIMULTIMODALAGENT_EXPORT Teams {
public:
    Teams(std::shared_ptr<Model>, std::shared_ptr<ToolRegistry>,
        std::shared_ptr<const PermissionPolicy>, EngineOptions parentOptions, TeamsOptions);
    ~Teams();
    Teams(const Teams&) = delete;
    Teams& operator=(const Teams&) = delete;

    ToolResult create(const ToolContext&, const ii::json::Object&);
    ToolResult spawn(const ToolContext&, const ii::json::Object&);
    ToolResult send(const ToolContext&, const ii::json::Object&);
    ToolResult remove(const ToolContext&);
    ii::json::Object status(const std::string& sessionId) const;
    ii::json::Object inbox(const std::string& sessionId, int offset = 0, int limit = 100) const;
    ii::json::Object stop(const std::string& leaderSessionId, const std::string& name);
    ii::json::Object wait(const std::string& sessionId, int timeoutMs = 30000,
        const CancellationToken& = {}) const;

    std::string taskList(const std::string& sessionId) const;
    std::shared_ptr<TaskStore> taskStore() const;
    static void attach(EngineOptions&, std::shared_ptr<Teams>);
    void close();
private:
    class Impl;
    std::unique_ptr<Impl> d;
    static std::vector<Tool> tools(std::weak_ptr<Teams>, bool leaderTools = true);
};
}
