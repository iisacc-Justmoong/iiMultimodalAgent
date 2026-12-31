#pragma once
#include <string>
#include <vector>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
struct ToolSearchOptions {
    bool enabled = true; // false publishes every tool eagerly.
    int maxResults = 20;
    int maxActiveTools = 64; // Most recently selected/used deferred definitions.
};
// Search names/descriptions/app metadata, require +terms, or select:name1,name2.
// Selecting a definition never grants permission to execute it.
IIMULTIMODALAGENT_EXPORT ToolResult searchTools(const std::vector<ToolDefinition>&, const std::string& query,
    int maxResults = 5);
namespace detail {
// Called on an isolated turn snapshot. The complete original transcript is used
// for selection recovery even after compaction; schemas are checked afresh.
void prepareToolDiscovery(ToolRegistry&, const Session&, const ToolSearchOptions&);
}
}
