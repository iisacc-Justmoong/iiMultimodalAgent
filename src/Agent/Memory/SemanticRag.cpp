#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <AgentFiles.h>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/SemanticRag.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>

namespace iiMultimodalAgent::agent {
namespace {
constexpr std::int64_t maxCacheBytes = 64 * 1024 * 1024;
constexpr int maxChunks = 8192, maxDimension = 4096;
constexpr std::int64_t maxCoordinates = 2 * 1024 * 1024;
void require(bool ok, const std::string& message, ErrorCode code = ErrorCode::InvalidArgument) {
    if (!ok) throw Error(code, message);
}
std::string digest(const std::string& bytes) {
    return std::string(iiFileProvider::native::sha256(bytes));
}
std::string key(const KnowledgeHit& hit) {
    return digest(ii::json::serialize(ii::json::Array{hit.sourceId, hit.page, hit.sha256, hit.startByte, hit.endByte}));
}
std::string fusionKey(const KnowledgeHit& hit) {
    return digest(ii::json::serialize(ii::json::Array{hit.sourceId, hit.sourceUri, hit.revision, hit.locator,
        hit.page, hit.sha256, hit.startByte, hit.endByte}));
}
void queryLimits(const std::string& query, int limit) {
    const auto bytes = query;
    require(!ii::core::trim_ascii(query).empty() && bytes.size() <= 4096 && !query.contains('\0')
        && std::string(bytes) == query && limit >= 1 && limit <= 50, "Invalid semantic query or limit");
}
std::string fingerprint(const EmbeddingProvider& provider, const CancellationToken& token) {
    token.throwIfCancelled();
    const auto value = provider.fingerprint(token);
    const auto bytes = value;
    require(!ii::core::trim_ascii(value).empty() && bytes.size() <= 1024 && !value.contains('\0')
        && std::string(bytes) == value,
            "Invalid embedding fingerprint");
    return value;
}
std::vector<float> unit(const std::vector<float>& values) {
    require(!values.empty() && values.size() <= maxDimension, "Invalid embedding dimension", ErrorCode::IntegrityFailure);
    double squared = 0;
    for (float value : values) {
        require(std::isfinite(value), "Non-finite embedding", ErrorCode::IntegrityFailure);
        squared += double(value) * double(value);
    }
    require(std::isfinite(squared) && squared > 0, "Zero or invalid embedding", ErrorCode::IntegrityFailure);
    const double norm = std::sqrt(squared);
    std::vector<float> result; result.reserve(values.size());
    for (float value : values) result.push_back(float(double(value) / norm));
    return result;
}
struct Cache {
    std::string fingerprint;
    int dimension = 0;
    std::map<std::string, std::vector<float>> vectors;
};
Cache readCache(const std::string& path, bool missingAllowed) {
    const iiFileProvider::fsio::PathInfo info(path);
    require(!info.linked(), "Vector cache may not be a symbolic link", ErrorCode::StorageFailure);
    if (!info.exists()) {
        require(missingAllowed, "Semantic index is not built; refresh it first", ErrorCode::NotFound);
        return {};
    }
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);
    require(info.regular() && agent_files::openRead(file,filePathForIO), "Cannot read vector cache", ErrorCode::StorageFailure);
    const auto bytes = agent_files::read(file,maxCacheBytes + 1);
    require(bytes.size() <= maxCacheBytes && !file.failed(),
            "Vector cache exceeds its size limit or cannot be read", ErrorCode::StorageFailure);
    
    const auto parsed = ii::json::read_document(bytes).value_or(ii::json::Item{});
    require(parsed.is_object(), "Invalid vector cache", ErrorCode::IntegrityFailure);
    const auto object = parsed.object();
    require(object.field("schema") == "iisacc.embeddings/1" && object.field("fingerprint").is_text()
        && object.field("dimension").is_number() && object.field("vectors").is_array(),
        "Unsupported vector cache schema", ErrorCode::IntegrityFailure);
    Cache result; result.fingerprint = object.field("fingerprint").text();
    const double dimension = object.field("dimension").number();
    require(!result.fingerprint.empty() && std::isfinite(dimension) && dimension >= 0
        && dimension <= maxDimension && std::floor(dimension) == dimension, "Invalid vector cache metadata", ErrorCode::IntegrityFailure);
    result.dimension = int(dimension);
    const auto rows = object.field("vectors").array();
    require(rows.size() <= maxChunks && std::int64_t(rows.size()) * result.dimension <= maxCoordinates
        && (rows.empty() == (result.dimension == 0)),
            "Invalid vector cache size", ErrorCode::IntegrityFailure);
    for (const auto& value : rows) {
        require(value.is_object(), "Invalid vector cache entry", ErrorCode::IntegrityFailure);
        const auto row = value.object();
        const auto id = row.field("key").text();
        const auto vector = row.field("value").array();
        require(id.size() == 64 && row.field("value").is_array() && vector.size() == result.dimension,
                "Invalid cached embedding", ErrorCode::IntegrityFailure);
        std::vector<float> values; values.reserve(vector.size());
        for (const auto& number : vector) {
            require(number.is_number() && std::isfinite(number.number()), "Invalid cached coordinate", ErrorCode::IntegrityFailure);
            values.push_back(float(number.number()));
        }
        auto normalized = unit(values);
        require(result.vectors.emplace(id, std::move(normalized)).second, "Duplicate cached embedding", ErrorCode::IntegrityFailure);
    }
    return result;
}
void writeCache(const std::string& path, const Cache& cache, const CancellationToken& token) {
    ii::json::Array entries;
    for (const auto& [id, values] : cache.vectors) {
        token.throwIfCancelled();
        ii::json::Array vector; for (float value : values) vector.push_back(double(value));
        entries.push_back(ii::json::Object{{"key", id}, {"value", vector}});
    }
    const auto bytes = ii::json::serialize(ii::json::Object{{"schema", "iisacc.embeddings/1"},
        {"fingerprint", cache.fingerprint}, {"dimension", cache.dimension}, {"vectors", entries}});
    require(bytes.size() <= maxCacheBytes, "Vector cache exceeds its size limit", ErrorCode::ResourceLimit);
    require(!iiFileProvider::fsio::PathInfo(path).linked(), "Vector cache may not be a symbolic link", ErrorCode::StorageFailure);
    iiFileProvider::native::AtomicSave file; 
    require(agent_files::stage(file,iiFileProvider::fsio::path(path)) && file.setPermissions(std::filesystem::perms::owner_read | std::filesystem::perms::owner_write),
            "Cannot create private vector cache", ErrorCode::StorageFailure);
    require(agent_files::write(file.device(),bytes) == bytes.size(), "Cannot write vector cache", ErrorCode::StorageFailure);
    token.throwIfCancelled();
    require(file.commit().succeeded, "Cannot commit vector cache", ErrorCode::StorageFailure);
}
std::map<std::string, KnowledgeHit> snapshot(const KnowledgeIndex& source, const SemanticOptions& options, const CancellationToken& token) {
    const auto chunks = source.chunks(options.maxChunkCodeUnits, options.overlapCodeUnits, token);
    require(chunks.size() <= maxChunks, "Knowledge snapshot exceeds vector index limit", ErrorCode::ResourceLimit);
    std::map<std::string, KnowledgeHit> result;
    for (const auto& hit : chunks) {
        token.throwIfCancelled();
        require(result.emplace(key(hit), hit).second, "Duplicate knowledge chunk", ErrorCode::IntegrityFailure);
    }
    return result;
}
template<class T> T await(std::future<T> future, const CancellationToken& token) {
    while (future.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) token.throwIfCancelled();
    token.throwIfCancelled();
    return future.get();
}
}

LocalEmbeddingProvider::LocalEmbeddingProvider(Service& service, LocalEmbeddingOptions options)
    :service_(&service), options_(std::move(options)) {
    const auto valid = [](const std::string& value, int max) {
        const auto bytes = value;
        return bytes.size() <= max && !value.contains('\0') && std::string(bytes) == value;
    };
    require(!ii::core::trim_ascii(options_.model).empty() && options_.model.size() <= 1024
        && valid(options_.model, 1024) && valid(options_.queryPrefix, 4096) && valid(options_.documentPrefix, 4096),
        "Invalid local embedding options");
}
std::string LocalEmbeddingProvider::fingerprint(const CancellationToken& token) const {
    const auto record = await(service_->resolveModel(options_.model), token);
    require(std::ranges::contains(record.manifest.capabilities, "embedding") && !record.manifest.files.empty(),
            "Model must declare embedding and contain fingerprinted files", ErrorCode::RuntimeUnavailable);
    for (const auto& file : record.manifest.files)
        require(file.sha256.size() == 64, "Model file has no SHA-256 fingerprint", ErrorCode::IntegrityFailure);
    const auto loaded = await(service_->models(), token);
    for (const auto& info : loaded) if (info.model.manifest.id == record.manifest.id) {
        require(iiLocalLLM::manifestObject(info.model.manifest) == iiLocalLLM::manifestObject(record.manifest),
                "Loaded embedding model no longer matches the installed manifest", ErrorCode::IntegrityFailure);
        const ii::json::Object descriptor{{"adapter", "iilocal-embedding/1"},
            {"manifest", iiLocalLLM::manifestObject(record.manifest)}, {"context", info.contextTokens},
            {"options", info.options}, {"query_prefix", options_.queryPrefix}, {"document_prefix", options_.documentPrefix}};
        return digest(ii::json::serialize(descriptor));
    }
    throw Error(ErrorCode::RuntimeUnavailable, "Load the embedding model before indexing or searching");
}
std::vector<float> LocalEmbeddingProvider::embed(const std::string& text, EmbeddingPurpose purpose, const CancellationToken& token) const {
    const auto prefix = purpose == EmbeddingPurpose::Query ? options_.queryPrefix : options_.documentPrefix;
    return await(service_->embedText(options_.model, prefix + text, token), token);
}

class SemanticKnowledgeIndex::Impl {
public:
    Impl(std::shared_ptr<const KnowledgeIndex> source, std::shared_ptr<const EmbeddingProvider> provider,
         std::string path, SemanticOptions options)
        :source(std::move(source)), provider(std::move(provider)), path(std::move(path)), options(options) {
        const iiFileProvider::fsio::PathInfo info(this->path);
        require(this->source && this->provider && info.nativePath().is_absolute() && iiFileProvider::fsio::PathInfo(info.parent()).directory()
            && !info.linked() && std::isfinite(options.minimumSimilarity)
            && options.minimumSimilarity >= -1 && options.minimumSimilarity <= 1
            && options.maxChunkCodeUnits >= 32 && options.maxChunkCodeUnits <= 900
            && options.overlapCodeUnits >= 0 && options.overlapCodeUnits < options.maxChunkCodeUnits / 2,
            "Invalid semantic index configuration");
        this->path = info.absolute();
        const iiFileProvider::fsio::PathInfo sourceInfo(this->source->storagePath());
        const auto sourcePath = agent_text::fold((iiFileProvider::fsio::PathInfo(sourceInfo.parent()).canonical() + '/' + sourceInfo.name()));
        const auto vectorPath = agent_text::fold((iiFileProvider::fsio::PathInfo(info.parent()).canonical() + '/' + info.name()));
        require(sourcePath != vectorPath && sourcePath + ".lock" != vectorPath && vectorPath + ".lock" != sourcePath,
                "Vector cache must not overlap the knowledge store or its lock");
    }
    std::shared_ptr<const KnowledgeIndex> source;
    std::shared_ptr<const EmbeddingProvider> provider;
    std::string path;
    SemanticOptions options;
};
SemanticKnowledgeIndex::SemanticKnowledgeIndex(std::shared_ptr<const KnowledgeIndex> source,
    std::shared_ptr<const EmbeddingProvider> provider, std::string path, SemanticOptions options)
    :d(std::make_shared<Impl>(std::move(source), std::move(provider), std::move(path), options)) {}
void SemanticKnowledgeIndex::refresh(const CancellationToken& token) {
    token.throwIfCancelled();
    iiFileProvider::native::FileLease lock(d->path + ".lock");
    require(agent_files::acquireFor(lock,5000), "Vector cache is locked", ErrorCode::Timeout);
    const auto initial = snapshot(*d->source, d->options, token);
    const auto model = fingerprint(*d->provider, token);
    const auto previous = readCache(d->path, true);
    Cache next; next.fingerprint = model;
    bool changed = previous.fingerprint != model || previous.vectors.size() != initial.size();
    for (const auto& [id, hit] : initial) {
        token.throwIfCancelled();
        std::vector<float> vector;
        const auto old = previous.vectors.find(id);
        if (previous.fingerprint == model && old != previous.vectors.end()) vector = old->second;
        else { changed = true; vector = unit(d->provider->embed(hit.text, EmbeddingPurpose::Document, token)); }
        if (!next.dimension) next.dimension = int(vector.size());
        require(vector.size() == next.dimension, "Embedding dimensions changed", ErrorCode::IntegrityFailure);
        require(std::int64_t(initial.size()) * next.dimension <= maxCoordinates,
                "Embedding index exceeds coordinate limit", ErrorCode::ResourceLimit);
        next.vectors.emplace(id, std::move(vector));
    }
    require(fingerprint(*d->provider, token) == model, "Embedding model changed during indexing", ErrorCode::IntegrityFailure);
    const auto current = snapshot(*d->source, d->options, token);
    require(current.size() == initial.size() && std::equal(initial.begin(), initial.end(), current.begin(),
        [](const auto& a, const auto& b) { return a.first == b.first; }),
        "Knowledge changed during indexing; retry refresh", ErrorCode::IntegrityFailure);
    if (!changed) return;
    writeCache(d->path, next, token);
}
std::vector<KnowledgeHit> SemanticKnowledgeIndex::search(const std::string& query, int limit, const CancellationToken& token) const {
    queryLimits(query, limit); token.throwIfCancelled();
    const auto chunks = snapshot(*d->source, d->options, token);
    const auto model = fingerprint(*d->provider, token);
    const auto cache = readCache(d->path, false);
    require(cache.fingerprint == model && cache.vectors.size() == chunks.size(),
            "Semantic index is stale; refresh it first", ErrorCode::IntegrityFailure);
    for (const auto& [id, hit] : chunks) {
        (void)hit;
        require(cache.vectors.contains(id), "Semantic index is stale; refresh it first", ErrorCode::IntegrityFailure);
    }
    if (chunks.empty()) return {};
    const auto vector = unit(d->provider->embed(query, EmbeddingPurpose::Query, token));
    require(vector.size() == cache.dimension && fingerprint(*d->provider, token) == model,
            "Embedding model or dimension changed", ErrorCode::IntegrityFailure);
    std::vector<KnowledgeHit> result;
    for (const auto& [id, hit] : chunks) {
        token.throwIfCancelled();
        const auto& candidate = cache.vectors.at(id);
        double cosine = 0;
        for (std::ptrdiff_t i = 0; i < vector.size(); ++i) cosine += double(vector[i]) * double(candidate[i]);
        cosine = std::clamp(cosine, -1.0, 1.0);
        if (cosine < d->options.minimumSimilarity) continue;
        auto item = hit; item.rankingScore = cosine; result.push_back(std::move(item));
    }
    std::stable_sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        if (a.rankingScore != b.rankingScore) return a.rankingScore > b.rankingScore;
        if (a.sourceId != b.sourceId) return a.sourceId < b.sourceId;
        if (a.page != b.page) return a.page < b.page;
        return a.startByte < b.startByte;
    });
    if (result.size() > limit) result.resize(limit);
    return result;
}

HybridKnowledgeRetriever::HybridKnowledgeRetriever(std::shared_ptr<const KnowledgeRetriever> lexical,
    std::shared_ptr<const KnowledgeRetriever> semantic):lexical_(std::move(lexical)), semantic_(std::move(semantic)) {
    require(lexical_ && semantic_, "Hybrid retrieval requires two retrievers");
}
std::vector<KnowledgeHit> HybridKnowledgeRetriever::search(const std::string& query, int limit, const CancellationToken& token) const {
    queryLimits(query, limit); token.throwIfCancelled();
    std::map<std::string, KnowledgeHit> combined;
    auto add = [&](const std::vector<KnowledgeHit>& hits) {
        require(hits.size() <= 50, "Retriever exceeded hybrid candidate limit", ErrorCode::IntegrityFailure);
        std::set<std::string> seen;
        for (std::ptrdiff_t i = 0; i < hits.size(); ++i) {
            token.throwIfCancelled();
            (void)toJson(hits[i]); // Validate source metadata and byte range before exposing it.
            const auto id = fusionKey(hits[i]);
            require(!seen.contains(id), "Duplicate hybrid candidate", ErrorCode::IntegrityFailure);
            seen.insert(id);
            const double rank = 1.0 / (60.0 + double(i + 1));
            const auto it = combined.find(id);
            if (it == combined.end()) { auto item = hits[i]; item.rankingScore = rank; combined.emplace(id, std::move(item)); }
            else it->second.rankingScore += rank;
        }
    };
    add(lexical_->search(query, 50, token));
    add(semantic_->search(query, 50, token));
    std::vector<KnowledgeHit> result; for (const auto& [id, hit] : combined) { (void)id; result.push_back(hit); }
    std::stable_sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        if (a.rankingScore != b.rankingScore) return a.rankingScore > b.rankingScore;
        if (a.sourceId != b.sourceId) return a.sourceId < b.sourceId;
        if (a.page != b.page) return a.page < b.page;
        return a.startByte < b.startByte;
    });
    if (result.size() > limit) result.resize(limit);
    return result;
}
} // namespace iiMultimodalAgent::agent
