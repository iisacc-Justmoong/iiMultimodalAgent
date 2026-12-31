#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>

#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent {
struct ProjectContextOptions {
    bool enabled = true;
    // Empty means the session's working directory. Never discover above this root.
    std::string rootDirectory;
    std::vector<std::string> excludes; // Root-relative globs; applies to instructions and imports.
    int maxFileBytes = 128 * 1024;
    int maxTotalBytes = 512 * 1024;
    int maxFiles = 256;
    int maxScannedEntries = 4096;
    int maxImportDepth = 5; // The entrypoint is depth zero.
    int maxTargetPaths = 128;
};
struct InstructionFile {
    std::string path; // Canonical absolute path.
    std::string scopeDirectory;
    std::string parent; // Importing file, if any.
    std::string content;
    std::vector<std::string> patterns;
    std::string sha256; // Unmodified file bytes, including frontmatter/comments.
    bool transformed = false;
};
struct IIMULTIMODALAGENT_EXPORT ProjectContext {
    std::string workingDirectory;
    std::vector<InstructionFile> files;
    std::vector<std::string> targetPaths;
    std::string fingerprint; // Ordered, rendered snapshot, including target scopes.
    Message message() const; // Ephemeral user context; never a system instruction.
    ii::json::Object toJson(bool includeContent = true) const;
};
// A fresh bounded snapshot. Missing entrypoints are normal; malformed rules,
// unsafe imports and resource exhaustion fail explicitly. No home/network access.
IIMULTIMODALAGENT_EXPORT ProjectContext loadProjectContext(const std::string& workingDirectory,
    const std::vector<std::string>& targetPaths = {}, const ProjectContextOptions& = {}, const CancellationToken& = {});
// Collect explicit run scopes and paths observed by host workspace tools.
IIMULTIMODALAGENT_EXPORT std::vector<std::string> projectContextPaths(const std::vector<Message>&);
}
