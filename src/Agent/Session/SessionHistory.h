#pragma once
#include <iiJson/Document.h>
#include <string>
#include <cstdint>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
struct SessionHistoryOptions {
    int maxSessions = 1024; // Bounds directory entries as well as matching sessions.
    int maxScanBytes = 16 * 1024 * 1024; // Per page, including immutable header reads.
    int maxRecordBytes = 4 * 1024 * 1024;
    int maxRecordsPerPage = 20000;
    int maxSnippetCharacters = 1024; // UTF-16 units, without splitting surrogate pairs.
    int maxCursors = 16;
    int cursorLifetimeMs = 300000;
};
// Read-only access to one host-owned SessionStore. It never acquires a writer
// lease or repairs an interrupted tail. Search is literal, not semantic/regex.
// Cursors are short-lived, single-use and bound to this instance + owner session.
class IIMULTIMODALAGENT_EXPORT SessionHistory {
public:
    explicit SessionHistory(std::string sessionsDirectory, SessionHistoryOptions = {});
    ii::json::Object search(const std::string& ownerSessionId,const std::string& workspace,
        const ii::json::Object& arguments,const CancellationToken& = {}) const;
    Tool tool(bool deferred = false) const;
    // Host-only scheduling metadata. Excludes the current owner and returns
    // same-workspace transcripts modified strictly after sinceMs. No content.
    ii::json::Array recent(const std::string& ownerSessionId,const std::string& workspace,std::int64_t sinceMs,
        const CancellationToken& = {}) const;
private:
    class Impl;
    std::shared_ptr<Impl> d;
};
}
