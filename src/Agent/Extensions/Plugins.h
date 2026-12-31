#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>
#include <cstdint>

#include <iiMultimodalAgent/agent/Skills.h>
#include <iiMultimodalAgent/agent/AgentProfiles.h>
#include <iiMultimodalAgent/agent/Lsp.h>

namespace iiMultimodalAgent::agent {
struct PluginStoreOptions {
    std::string directory; // Explicit private host directory; never inferred from a project or HOME.
    int maxPlugins = 64;
    int maxEntries = 8192;
    std::int64_t maxPackageBytes = 128 * 1024 * 1024;
    int maxFileBytes = 8 * 1024 * 1024;
};
struct IIMULTIMODALAGENT_EXPORT PluginInfo {
    std::string name, version, description, sha256, root, dataDirectory;
    bool enabled = true;
    std::string status; // disabled, blocked, or configured (not a running-server claim).
    std::vector<std::string> dependencies, blockedBy, unsupportedFeatures;
    ii::json::Object contributions;
    ii::json::Object toJson(bool includePaths = false) const;
};
struct PluginHookConfiguration {
    std::string pluginName, root, dataDirectory;
    ii::json::Object settings;
};
// Value snapshot. Store changes apply only to the next snapshot/host start.
// Older cache revisions and persistent data are retained on update/uninstall.
struct IIMULTIMODALAGENT_EXPORT PluginSnapshot {
    std::string revision, storeDirectory;
    std::vector<PluginInfo> plugins;
    std::vector<SkillSource> skills;
    std::vector<AgentProfileSource> agents;
    std::vector<PluginHookConfiguration> hooks;
    ii::json::Object mcpServers;
    std::map<std::string, std::map<std::string, std::string>> mcpVariables;
    LspOptions lsp;
    ii::json::Object toJson() const; // No commands, prompts, environment, credentials or local paths.
};
class IIMULTIMODALAGENT_EXPORT PluginStore {
public:
    explicit PluginStore(PluginStoreOptions);
    PluginInfo install(const std::string& sourceDirectory, bool enabled = true, const CancellationToken& = {});
    void setEnabled(const std::string& name, bool enabled);
    void uninstall(const std::string& name); // Removes the selection, retains cache and data.
    ii::json::Array list() const;
    PluginSnapshot snapshot(const CancellationToken& = {}) const;
    std::string directory() const;
private:
    PluginStoreOptions options;
};
}
