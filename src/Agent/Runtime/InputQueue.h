#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>

#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent {
struct InputQueueOptions {
    int maxPending = 256;
    int maxTextCharacters = 65536;
    std::int64_t maxBytes = 8 * 1024 * 1024;
    int lockTimeoutMs = 5000;
};
// Persistent per-session input, separate from the transcript writer lease.
class IIMULTIMODALAGENT_EXPORT InputQueue {
public:
    explicit InputQueue(std::string directory, InputQueueOptions = {});
    ii::json::Object enqueue(const std::string& sessionId, const ii::json::Object& input, const CancellationToken& = {}) const;
    // Trusted producer identity, not a wire input field. Replays of an identical
    // pending item return that item; conflicting payloads are rejected. Transcript
    // delivery continues to deduplicate this identity after acknowledgement.
    ii::json::Object enqueueIdentified(const std::string& sessionId, const std::string& inputId,
        const ii::json::Object& input, const CancellationToken& = {}) const;
    ii::json::Object snapshot(const std::string& sessionId, int offset = 0, int limit = 100, const CancellationToken& = {}) const;
    ii::json::Object remove(const std::string& sessionId, const std::string& inputId, const CancellationToken& = {}) const;
    // Trusted lifecycle transfer of selected pending notifications. Preserves
    // IDs/payload, assigns destination ordering, writes destination before source
    // acknowledgement. Retrying after a partial write is safe; delivery must
    // deduplicate IDs by payload, excluding the queue-local sequence number.
    // Never call from a delivery callback. Both delivery locks are acquired.
    // pendingAtDestination receives the selected IDs still queued at destination,
    // including an earlier interrupted transfer. from==to only queries those IDs.
    int transferNotifications(const std::string& from,const std::string& to,const std::vector<std::string>& inputIds,const CancellationToken& = {},std::vector<std::string>* pendingAtDestination = nullptr) const;
    // Calls persist under the queue lock, then acknowledges each committed item.
    // persist must be idempotent by input.id and must not re-enter this queue or
    // call external observers. A crash between persist and acknowledgement can
    // replay this callback; the transcript must deduplicate the stable ID.
    int deliver(const std::string& sessionId, bool includeLater, int limit,
        const std::function<void(const ii::json::Object&)>& persist, const CancellationToken& = {}) const;
    // Preparation runs outside queue.lock, so it may inspect/enqueue/remove input.
    // A separate delivery lock serializes consumers; prepare must not re-enter deliver.
    // Persist returns false to end the batch after acknowledging this item.
    // Withdrawn inputs are skipped before persist. Prepared external effects can
    // repeat after a crash; persist must still deduplicate the stable input ID.
    int deliver(const std::string& sessionId, bool includeLater, int limit,
        const std::function<ii::json::Object(const ii::json::Object&)>& prepare,
        const std::function<bool(const ii::json::Object&,const ii::json::Object&)>& persist,
        const CancellationToken& = {}) const;
private:
    std::string directory_;
    InputQueueOptions options_;
};
}
