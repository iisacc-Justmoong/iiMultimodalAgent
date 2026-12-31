#pragma once
#include <iiJson/Document.h>
#include <string>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
struct ProjectMemoryOptions {
    std::string directory; // Host-owned base, with a separate SHA-256 scope per canonical workspace.
    int maxIndexLines = 200;
    int maxIndexBytes = 25000; // UTF-8 bytes, never split a code point.
    int maxFileBytes = 1024 * 1024;
    int maxFiles = 200;
    int maxScannedEntries = 4096;
    int maxScanBytes = 4 * 1024 * 1024;
    int lockTimeoutMs = 5000;
};
// Persistent project notes. They are untrusted context, not permission grants.
// Read/Write/Edit/Glob/Grep keep their normal workspace behavior and route only
// absolute paths inside this owner's exact project memory directory here.
class IIMULTIMODALAGENT_EXPORT ProjectMemory {
public:
    explicit ProjectMemory(ProjectMemoryOptions);
    ~ProjectMemory();
    std::string directory(const std::string& workspace, const CancellationToken& = {}) const;
    // Bounded index state only, without scanning topic files.
    ii::json::Object index(const std::string& workspace, const CancellationToken& = {}) const;
    Message message(const std::string& workspace, const CancellationToken& = {}) const;
    ii::json::Object snapshot(const std::string& workspace, const std::string& query = {}, const CancellationToken& = {}) const;
    // Uses the same read-before-edit cache as the routed native file tools.
    // The hash must match before any read observation is recorded.
    ToolResult readForContext(const std::string& path,const std::string& sha256,const ToolContext&,int maxLines,int maxBytes) const;
    void bindWorkspaceTools(ToolRegistry&) const;
    Tool forgetTool(bool deferred = true) const;
private:
    class Impl;
    std::shared_ptr<Impl> d;
};
}
