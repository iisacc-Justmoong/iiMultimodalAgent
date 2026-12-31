#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>


#include <iiMultimodalAgent/agent/Tools.h>
#include <functional>
#include <memory>

namespace iiMultimodalAgent::agent {

// The host extracts and supplies text. A caption or transcript is text, not
// proof that this component has inspected the corresponding media bytes.
struct KnowledgePage {
    std::string locator; // Host-owned page, time range, canvas object, or other locator.
    std::string text;
};
struct KnowledgeSource {
    std::string id, title, uri, revision, kind;
    std::vector<KnowledgePage> pages;
};
struct KnowledgeHit {
    std::string sourceId, title, sourceUri, revision, kind, locator, sha256, text;
    int page = 0; // One-based index into the submitted pages.
    std::int64_t startByte = 0, endByte = 0; // UTF-8 byte interval in the submitted page.
    double rankingScore = 0; // Retriever-specific ranking signal, not a calibrated probability.
};

class IIMULTIMODALAGENT_EXPORT KnowledgeRetriever {
public:
    virtual ~KnowledgeRetriever() = default;
    // Implementations may be called concurrently and must cooperate with cancellation.
    virtual std::vector<KnowledgeHit> search(const std::string& query, int limit,
                                       const CancellationToken& = {}) const = 0;
};

// Explicitly populated local snapshot. No automatic scanning or network access.
// Updates are process-locked and atomically replace the JSON snapshot.
class IIMULTIMODALAGENT_EXPORT KnowledgeIndex final : public KnowledgeRetriever {
public:
    explicit KnowledgeIndex(std::string absoluteFilePath);
    std::string storagePath() const;
    void upsert(const KnowledgeSource&, const CancellationToken& = {});
    bool remove(const std::string& sourceId, const CancellationToken& = {});
    // A point-in-time chunk snapshot, including pages with no lexical match.
    std::vector<KnowledgeHit> chunks(const CancellationToken& = {}) const;
    std::vector<KnowledgeHit> chunks(int maxCodeUnits, int overlapCodeUnits, const CancellationToken& = {}) const;
    std::vector<KnowledgeHit> search(const std::string&, int limit,
                               const CancellationToken& = {}) const override;
private:
    std::string path_;
};

IIMULTIMODALAGENT_EXPORT ii::json::Object toJson(const KnowledgeSource&);
IIMULTIMODALAGENT_EXPORT KnowledgeSource knowledgeSourceFromJson(const ii::json::Object&);
IIMULTIMODALAGENT_EXPORT ii::json::Object toJson(const KnowledgeHit&);

struct EvidenceJudgment {
    long double relevance = 0, answerability = 0;
    bool complete = false;
};
struct RagOptions {
    int initialLimit = 6, expandedLimit = 24, maxEvidenceBytes = 16000;
    long double minRelevance = 0.7L, minAnswerability = 0.8L;
    // Optional trusted, calibrated host scorer. When absent, lexical matches
    // are presented without asserting relevance or answerability probabilities.
    std::function<EvidenceJudgment(const std::string&, const KnowledgeHit&, const CancellationToken&)> score;
};
enum class RagStatus { Answered, InsufficientEvidence, InvalidCitations };
struct RagResult {
    RagStatus status = RagStatus::InsufficientEvidence;
    std::string text;
    std::vector<KnowledgeHit> evidence; // Evidence supplied to the model, not claim-level verification.
    int attempts = 0;
    bool decisionGateUsed = false;
    Usage usage;
};

// Direct host API: it calls the injected Model without an Engine tool policy.
// Hosts that require Engine permission/decision handling should use the tool.
class IIMULTIMODALAGENT_EXPORT Rag final {
public:
    Rag(std::shared_ptr<const KnowledgeRetriever>, std::shared_ptr<Model>, RagOptions = {});
    RagResult answer(const std::string& query, const std::string& modelName,
                     const CancellationToken& = {}) const;
private:
    std::shared_ptr<const KnowledgeRetriever> retriever_;
    std::shared_ptr<Model> model_;
    RagOptions options_;
};

// The authorizer is mandatory and evaluates every invocation. It must enforce
// tenant/session ownership; workspace equality alone is not tenant isolation.
IIMULTIMODALAGENT_EXPORT Tool knowledgeSearchTool(
    std::shared_ptr<const KnowledgeRetriever>, std::string workspace,
    std::function<bool(const ToolContext&)> authorize, bool deferred = false);

} // namespace iiMultimodalAgent::agent
