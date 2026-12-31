#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
struct PermissionSettingsOptions {
    std::string workingDirectory;
    std::string userDirectory, managedDirectory, homeDirectory; // Explicit host paths; never infer another app's configuration.
    std::vector<std::string> enabledSources = {"user", "project", "local"}; // Flag and managed settings are always included.
    std::vector<std::string> flagFiles;
    std::vector<std::string> additionalDirectories; // Explicit host/CLI paths; relative to workingDirectory.
    ii::json::Object inlineSettings;
    PermissionMode fallbackMode = PermissionMode::Default;
    std::optional<PermissionMode> modeOverride;
    int maxFileBytes = 128 * 1024;
    int maxTotalBytes = 1024 * 1024;
    int maxFiles = 128;
    int maxDirectories = 128;
    int maxRuntimeSessions = 1024;
    int updateLockTimeoutMs = 5000;
};
struct IIMULTIMODALAGENT_EXPORT PermissionSettingsSnapshot {
    PermissionMode mode = PermissionMode::Default;
    bool managedRulesOnly = false, bypassDisabled = false;
    std::vector<PermissionRule> rules;
    ii::json::Array sources;
    std::vector<std::string> unsupportedFeatures;
    std::vector<std::string> workingDirectories;
    ii::json::Array additionalDirectories; // Input/source, resolved paths and validation status.
    ii::json::Object toJson() const; // Permission metadata only; unrelated settings values are never disclosed.
};
class IIMULTIMODALAGENT_EXPORT SettingsPermissionPolicy final : public PermissionPolicy {
public:
    explicit SettingsPermissionPolicy(PermissionSettingsOptions, std::vector<PermissionRule> cliRules = {},
        std::vector<PermissionRule> hostRules = {});
    PermissionSettingsSnapshot snapshot(const CancellationToken& = {}) const;
    PermissionDecision decide(const ToolDefinition&, const ii::json::Object&, const ToolContext&) const override;
    ii::json::Object describe(const ToolContext&) const override;
    std::vector<std::string> workingDirectories(const ToolContext&) const override;
    void applyUpdates(const ii::json::Array&,const ToolContext&) const override;
    void inheritSession(const ToolContext&,const ToolContext&) const override;
    void forgetSession(const ToolContext&) const override; // Drops only in-memory grants/mode; never edits settings files.
private:
    PermissionSettingsOptions options_;
    std::vector<PermissionRule> cliRules_, hostRules_;
    struct Runtime;
    struct State;
    std::shared_ptr<State> state_;
    std::unique_ptr<SettingsPermissionPolicy> workspacePolicy(const ToolContext&) const;
    PermissionSettingsSnapshot sessionSnapshot(const ToolContext&) const;
    PermissionSettingsSnapshot snapshotLocked(const ToolContext&,Runtime&,const std::map<std::string,ii::json::Object>&) const;
};
}
