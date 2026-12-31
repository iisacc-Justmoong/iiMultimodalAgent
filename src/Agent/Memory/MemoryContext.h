#pragma once
#include <string>
#include <vector>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
struct MemoryContext {
    std::string sessionId, workspace;
    ModelRequest request; // Exact parent request plus the completed assistant response.
    std::vector<Message> messages; // Model-visible conversation, excluding the host prompt prefix.
    std::shared_ptr<ToolRegistry> registry; // Stable native/MCP identity; definitions alone cannot grant execution.
    ToolContext context; // Only host paths/revision are retained; callbacks and cancellation are not inherited.
};
}
