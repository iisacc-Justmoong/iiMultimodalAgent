#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>

#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent {
struct IIMULTIMODALAGENT_EXPORT SubagentDefinition {
    std::string name = "general-purpose";
    std::string description = "Execute a delegated task in a separate conversation.";
    std::string systemPrompt;
    std::string model;
    std::vector<std::string> tools = {"*"};
    std::vector<std::string> disallowedTools;
    bool readOnly = false;
    int maxTurns = 32;
    std::string initialPrompt;
    std::vector<std::string> skills;
    bool background = false;
    std::string permissionMode; // Inherit unless supplied; never widens the parent policy.
    std::string source, path, directory, sha256;
    std::vector<std::string> unsupportedFeatures;
    ii::json::Object metadata;
    ii::json::Object toJson(bool includePrompt = false) const;
};
struct AgentProfileSource {
    std::string name, root, path, sha256, pluginRoot, pluginData;
    std::map<std::string, std::string> skillAliases;
};
struct AgentProfileOptions {
    bool enabled = true;
    bool includeBuiltins = true;
    bool includeProject = true;
    std::string projectBoundary; // Empty: nearest .git, home, or filesystem root.
    std::string userDirectory; // Explicit host path; the library never infers HOME.
    std::string managedDirectory;
    std::vector<std::string> pluginDirectories;
    std::vector<AgentProfileSource> pluginSources;
    std::vector<std::string> directories; // Flag-scope directories, highest priority first.
    ii::json::Object overrides; // Name -> JSON definition; same scope as CLI --agents.
    int maxFileBytes = 128 * 1024;
    int maxTotalBytes = 1024 * 1024;
    int maxProfiles = 256;
    int maxScannedEntries = 4096;
    // Optional, explicitly supplied discovery ceiling when projectBoundary
    // is unspecified. This never authorizes a separate user profile source.
    std::string homeBoundary;
};
struct IIMULTIMODALAGENT_EXPORT AgentProfileCatalog {
    std::vector<SubagentDefinition> profiles;
    ii::json::Array shadowed;
    ii::json::Array failedFiles;
    const SubagentDefinition& find(const std::string& name) const;
    ii::json::Object toJson() const;
};
// Metadata is fresh for each discovery. File bodies and their hashes are copied
// into the selected execution record, so in-flight execution stays immutable.
IIMULTIMODALAGENT_EXPORT AgentProfileCatalog discoverAgentProfiles(const std::string& workingDirectory,
    const AgentProfileOptions& = {}, const std::vector<SubagentDefinition>& hostDefinitions = {},
    const CancellationToken& = {});
}
