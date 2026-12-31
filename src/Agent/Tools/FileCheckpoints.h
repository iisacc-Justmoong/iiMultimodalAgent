#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>

#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent {
// Bounded, durable native-file history. Callers hold the session lease while
// binding a user message or mutating files. A separate lock protects the journal.
class IIMULTIMODALAGENT_EXPORT FileCheckpoints {
public:
    explicit FileCheckpoints(std::string directory);
    ii::json::Object checkpoint(const std::string& messageId,const ToolContext&) const;
    void track(const std::string& path,const std::optional<std::string>& before,const ToolContext&) const;
    ii::json::Object list(const ToolContext&) const;
    // Caller holds the source session lease. Copies verified blobs to a fresh
    // owner; an explicit message set keeps only matching snapshots and files.
    // The target must not exist. Failure cleans the newly created target.
    void fork(const ToolContext& source,const std::string& targetSessionId,
        const std::optional<std::vector<std::string>>& retainedMessageIds = {}) const;
    // Preflights every target and blob before mutation; each file is atomic,
    // the set is not. Partial failures report exactly which files were restored.
    ii::json::Object rewind(const std::string& messageId,bool dryRun,const ToolContext&,
        const std::string& expectedFingerprint = {}) const;
private:
    std::string directory_;
};
}
