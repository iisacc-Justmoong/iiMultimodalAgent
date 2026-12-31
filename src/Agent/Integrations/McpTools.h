#pragma once
#include <string>
#include <vector>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>
#include <iiMultimodalAgent/mcp/Client.h>

namespace iiMultimodalAgent::agent {
struct McpToolOptions {
    std::string serverName;
    std::string appId;
    // MCP annotations are hints from the remote server. The host must explicitly
    // trust that server before they influence automatic permission or scheduling.
    bool trustAnnotations = false;
    // Plugin convention: replace non-ASCII identifier characters with "_".
    // Normalization collisions are rejected; no tool silently wins.
    bool normalizeNames = false;
};
// Discover a full list before exposing tools. Returned handlers retain the client.
// Add these to a fresh registry (or at a host-controlled registry update boundary).
IIMULTIMODALAGENT_EXPORT std::vector<Tool> mcpTools(std::shared_ptr<mcp::Client>, const McpToolOptions&,
    CancellationToken = {});
}
