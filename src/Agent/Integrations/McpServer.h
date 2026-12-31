#pragma once
#include <string>
#include <memory>

#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/PermissionRequests.h>
#include <iiMultimodalAgent/mcp/Server.h>

namespace iiMultimodalAgent::agent {
struct McpServerOptions {
    std::string workingDirectory;
    std::string artifactsDirectory;
    std::string appId;
    ToolRunnerOptions tools;
    // Optional local agent tools. Each MCP connection receives its own conversation.
    std::shared_ptr<Engine> engine;
    std::shared_ptr<TaskStore> taskStore; // Optional connection-bound tasks when no Engine is provided.
    std::string model;
    std::string systemPrompt;
    GenerationOptions generation;
    int maxAgentTurns = 32;
    int maxAgentSessions = 64;
    std::optional<PermissionRequestsOptions> permissionRequests; // One channel per MCP connection.
};
// Exports a live registry through schema validation, policy and hooks. The export
// coordinates concurrent read-safe calls and exclusive calls across connections.
// The Engine must use its own registry, without the exported agent.run tool.
IIMULTIMODALAGENT_EXPORT mcp::ServerOptions mcpServerOptions(std::shared_ptr<ToolRegistry>,
    std::shared_ptr<const PermissionPolicy>, McpServerOptions);
}
