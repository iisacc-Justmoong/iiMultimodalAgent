#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>

#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent {
// Host-resolved document, including a legacy command Markdown file. A digest
// binds the selected cache revision; plugin variables expand only in the body.
struct SkillSource {
    std::string name, root, path, sha256, pluginRoot, pluginData;
    std::map<std::string, std::string> agentAliases;
};
// Built-ins are immutable library resources. Automatic is resolved by an
// Engine from its configured web capability; standalone discovery excludes
// them unless the caller explicitly selects Enabled.
enum class BuiltinSkillPolicy { Automatic, Enabled, Disabled };
struct SkillOptions {
    bool enabled = true;
    bool includeProject = true;
    // Explicit skills directories, highest priority first. Never inferred from HOME.
    // Each directory contains <name>/SKILL.md; the workspace's .claude/skills is last.
    std::vector<std::string> directories;
    std::vector<SkillSource> sources;
    int maxFileBytes = 128 * 1024;
    int maxTotalBytes = 512 * 1024;
    int maxSkills = 128;
    int maxScannedEntries = 4096;
    // The caller controls inclusion; no network or tool permissions are granted.
    BuiltinSkillPolicy builtins = BuiltinSkillPolicy::Automatic;
};
struct IIMULTIMODALAGENT_EXPORT SkillInfo {
    std::string name, displayName, description, argumentHint, whenToUse, version;
    std::string path, directory, sha256;
    std::vector<std::string> argumentNames, unsupportedFeatures;
    bool disableModelInvocation = false, userInvocable = true;
    std::string executionContext = "inline";
    std::string agent, model; // Fork target; model aliases must be authorized by the host.
    std::vector<std::string> allowedTools; // Requested invocation grants; host deny/ask and child scope remain authoritative.
    ii::json::Object toJson() const;
};
struct IIMULTIMODALAGENT_EXPORT SkillCatalog {
    std::vector<SkillInfo> skills;
    ii::json::Array shadowed;
    ii::json::Object toJson() const;
    Message message() const; // Metadata only, eligible model-invocable skills only.
};
enum class SkillInvocationSource { User, Model };
struct SkillForkRequest {
    Message prompt; // Already expanded in the calling session; never reread by the executor.
    GenerationOptions generation;
    int maxTurns = 32; // Further bounded by the child profile and host.
    std::vector<std::string> contextPaths;
};
struct SkillForkResult {
    RunResult result;
    ii::json::Object execution; // Child identity and final public execution record.
};
using SkillForkExecutor = std::function<SkillForkResult(const SkillForkRequest&, const ToolContext&)>;
// Fresh, bounded discovery. Bodies are read for validation but never included in the catalog.
// No ancestor/home scan, shell execution, network access or permission grants.
IIMULTIMODALAGENT_EXPORT SkillCatalog discoverSkills(const std::string& workingDirectory,
    const SkillOptions& = {}, const CancellationToken& = {});
// Returns a durable user message containing one expanded, immutable skill snapshot.
IIMULTIMODALAGENT_EXPORT Message loadSkill(const std::string& workingDirectory, const std::string& name,
    const std::string& arguments, const std::string& sessionId, SkillInvocationSource,
    const SkillOptions& = {}, const CancellationToken& = {});
}
