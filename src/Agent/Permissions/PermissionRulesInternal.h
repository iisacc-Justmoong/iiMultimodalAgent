#pragma once
#include <iiJson/Document.h>
#include <vector>

#include <iiMultimodalAgent/agent/PermissionRules.h>
#include <iiMultimodalAgent/agent/Tools.h>
namespace iiMultimodalAgent::agent::detail {
// Allow requires coverage of every Bash command. Deny/ask match any operation.
bool permissionRulesMatch(const std::vector<PermissionRule>&, const ToolDefinition&, const ii::json::Object&, const ToolContext&, bool allow);
// The caller must use a fixed system PATH and an empty startup environment.
// Classification is deliberately conservative and is not an OS sandbox.
bool readOnlyShell(const ii::json::Object&,const ToolContext&);
}
