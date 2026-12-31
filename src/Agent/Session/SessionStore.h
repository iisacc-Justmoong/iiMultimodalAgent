#pragma once
#include <string>
#include <vector>
#include <cstdint>

#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent {
class IIMULTIMODALAGENT_EXPORT SessionLease {
public:
    ~SessionLease();
    const Session& session() const;
    void append(Message message);
    void compact(Compaction checkpoint);
    // Host execution view only. The immutable on-disk authorization header stays unchanged.
    void setExecutionDirectory(std::string);
    std::string artifactsDirectory() const;
private:
    friend class SessionStore;
    class Impl;
    explicit SessionLease(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> d;
};
class IIMULTIMODALAGENT_EXPORT SessionStore {
public:
    explicit SessionStore(std::string directory, std::int64_t maxTranscriptBytes = 64 * 1024 * 1024);
    Session create(std::string model, std::string systemPrompt, std::string workingDirectory) const;
    // Atomically clones an immutable, already-paired snapshot with a fresh ID.
    // Optionally copies artifacts referenced by this snapshot from a trusted
    // source directory. Live jobs, grants and file checkpoints are not copied.
    // initialize receives the fresh ID before publication. It may append seed
    // messages; exceptions leave no session on disk. No store lock is held.
    Session createFromSnapshot(Session snapshot,
        const std::function<void(const std::string&, std::vector<Message>&)>& initialize = {},
        const std::string& sourceArtifactsDirectory = {}) const;
    // Copies a complete message boundary and its owned artifacts. beforePublish
    // runs with the source lease held, after cloning, before transcript publication.
    // Its caller must roll back any external state if publication throws.
    Session fork(const std::string& id, const std::string& throughMessageId = {},
        const std::function<void(const Session&)>& beforePublish = {}) const;
    // Lease excludes concurrent writers, including other processes, for the whole run.
    std::unique_ptr<SessionLease> acquire(const std::string& id) const;
    Session load(const std::string& id) const;
    // Reads only the immutable identity/workspace header, without a writer lease.
    // messages and compactions are empty; safe while an accepted run is active.
    Session metadata(const std::string& id) const;
    std::vector<std::string> list() const;
private:
    std::string directory_;
    std::int64_t maxTranscriptBytes_;
};
}
