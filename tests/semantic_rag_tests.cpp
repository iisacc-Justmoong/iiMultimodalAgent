#include <iiSDKCore/Core/Text/Encoding.h>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/SemanticRag.h>
#include "CTestSupport.h"
#include <limits>

using namespace iiLocalLLM;
namespace a = iiMultimodalAgent::agent;

namespace {
class Embeddings final : public a::EmbeddingProvider {
public:
    std::string version = "fixture-model-v1";
    mutable int documents = 0, queries = 0;
    bool invalid = false;
    bool wrongQueryDimension = false;
    mutable std::function<void()> onDocument;
    std::string fingerprint(const CancellationToken& token) const override { token.throwIfCancelled(); return version; }
    std::vector<float> embed(const std::string& text, a::EmbeddingPurpose purpose, const CancellationToken& token) const override {
        token.throwIfCancelled();
        if (purpose == a::EmbeddingPurpose::Document) {
            ++documents;
            if (onDocument) { auto callback = std::move(onDocument); callback(); }
        } else ++queries;
        if (invalid) return {std::numeric_limits<float>::quiet_NaN(), 1.0f};
        if (purpose == a::EmbeddingPurpose::Query && wrongQueryDimension) return {1.0f, 0.0f, 0.0f};
        if (ii::core::ascii_lower(text).contains(ii::core::ascii_lower("painting")) || ii::core::ascii_lower(text).contains(ii::core::ascii_lower("recover"))) return {1.0f, 0.0f};
        return {0.0f, 1.0f};
    }
};
class LocalModel final : public RuntimeModel, public EmbeddingRuntimeModel {
public:
    TokenList tokenize(const std::vector<ChatMessage>&, const CancellationToken&) override { return {1}; }
    std::unique_ptr<RuntimeContext> createContext(const CancellationToken&) override { return {}; }
    std::vector<float> embedText(const std::string& text, const CancellationToken& token) override {
        token.throwIfCancelled(); return text.starts_with("query: ") ? std::vector<float>{1, 0} : std::vector<float>{0, 1};
    }
};
class LocalRuntime final : public Runtime {
public:
    std::string id() const override { return "embedding-fixture"; }
    bool supportsModel(const ModelSpec& spec) const override { return spec.format == "test"; }
    std::vector<RuntimeDevice> devices(const HardwareInfo&) const override { return {{ComputeBackend::Cpu, {}}}; }
    MemoryEstimate estimateMemory(const ModelSpec&, int) const override { return {1024, 0, 0, "fixture"}; }
    std::shared_ptr<RuntimeModel> load(const ModelSpec&, const RuntimeDevice&, const CancellationToken&) override {
        return std::make_shared<LocalModel>();
    }
};
class AnswerModel final : public a::Model {
public:
    a::ModelRequest observed;
    a::ModelReply generate(const a::ModelRequest& request, const CancellationToken&,
                           const TextCallback&) override {
        observed = request; return {"The artwork was archived [S1].", {}};
    }
};
a::KnowledgeSource source(std::string id, std::string text, std::string revision = "v1") {
    return {id, "Creative project", "society://asset/" + id, revision, "document", {{"canvas:" + id, text}}};
}
struct Fixture {
    agent_ctest::Workspace root;
    std::shared_ptr<a::KnowledgeIndex> knowledge = std::make_shared<a::KnowledgeIndex>(root.join("sources.json"));
    std::shared_ptr<Embeddings> embeddings = std::make_shared<Embeddings>();
    std::string vectors = root.join("vectors.json");
    std::shared_ptr<a::SemanticKnowledgeIndex> semantic = std::make_shared<a::SemanticKnowledgeIndex>(
        knowledge, embeddings, vectors, a::SemanticOptions{.minimumSimilarity = 0.1});
};
}

class SemanticRagTests final {
public:
    void semanticMatchesBeyondLexicalAndRetainsProvenance() {
        Fixture f;
        f.knowledge->upsert(source("art", "The painting stays safe in its original archive."));
        f.knowledge->upsert(source("meal", "A recipe contains tomatoes."));
        CTEST_CHECK(f.knowledge->search("recover work", 5).empty());
        CTEST_THROWS(Error, (void)f.semantic->search("recover work", 5));
        f.semantic->refresh();
        const auto hits = f.semantic->search("recover work", 5);
        CTEST_COMPARE(hits.size(), 1); CTEST_COMPARE(hits.front().sourceId, std::string("art"));
        CTEST_COMPARE(hits.front().sourceUri, std::string("society://asset/art"));
        CTEST_COMPARE(hits.front().revision, std::string("v1"));
        CTEST_COMPARE(hits.front().locator, std::string("canvas:art"));
        CTEST_COMPARE(hits.front().sha256.size(), 64);
        CTEST_CHECK(hits.front().rankingScore > 0.99);
        CTEST_COMPARE(f.embeddings->documents, 2); CTEST_COMPARE(f.embeddings->queries, 1);
        auto model = std::make_shared<AnswerModel>();
        const auto answer = a::Rag(f.semantic, model).answer("recover work", "fixture");
        CTEST_COMPARE(answer.status, a::RagStatus::Answered);
        CTEST_COMPARE(answer.evidence.front().sourceId, std::string("art"));
        CTEST_CHECK(model->observed.messages.back().text.contains("The painting stays safe"));
    }
    void changesAndModelVersionsRequireRefreshWithoutStaleHits() {
        Fixture f;
        f.knowledge->upsert(source("art", "A painting is archived."));
        f.knowledge->upsert(source("meal", "A recipe is saved."));
        f.semantic->refresh(); CTEST_COMPARE(f.embeddings->documents, 2);
        f.semantic->refresh(); CTEST_COMPARE(f.embeddings->documents, 2);
        f.knowledge->upsert(source("art", "The painting changed.", "v2"));
        CTEST_THROWS(Error, (void)f.semantic->search("recover", 5));
        f.semantic->refresh(); CTEST_COMPARE(f.embeddings->documents, 3);
        CTEST_COMPARE(f.semantic->search("recover", 5).front().revision, std::string("v2"));
        CTEST_CHECK(f.knowledge->remove("art"));
        CTEST_THROWS(Error, (void)f.semantic->search("recover", 5));
        f.semantic->refresh(); CTEST_CHECK(f.semantic->search("recover", 5).empty());
        f.embeddings->version = "fixture-model-v2";
        CTEST_THROWS(Error, (void)f.semantic->search("recover", 5));
        f.semantic->refresh(); CTEST_COMPARE(f.embeddings->documents, 4);
    }
    void invalidEmbeddingsAndDamagedCachesFailClosed() {
        Fixture f; f.knowledge->upsert(source("art", "A painting.")); f.semantic->refresh();
        iiFileProvider::native::Device before(false); const auto beforePathForIO=iiFileProvider::fsio::path(f.vectors); CTEST_CHECK(agent_files::openRead(before,beforePathForIO)); const auto original = agent_files::read(before,before.size()); before.close();
        f.knowledge->upsert(source("art", "New painting.")); f.embeddings->invalid = true;
        CTEST_THROWS(Error, f.semantic->refresh());
        CTEST_CHECK(agent_files::openRead(before,beforePathForIO)); CTEST_COMPARE(agent_files::read(before,before.size()), original); before.close();
        CTEST_CHECK(agent_files::openWrite(before,beforePathForIO)); agent_files::write(before,"bad"); before.close();
        CTEST_THROWS(Error, f.semantic->refresh());
        CTEST_THROWS(Error, (void)f.semantic->search("recover", 5));
    }
    void hybridIncludesLexicalAndSemanticMatches() {
        Fixture f;
        f.knowledge->upsert(source("art", "The painting is safely stored."));
        f.knowledge->upsert(source("keyword", "Recover a lost layer from the archive."));
        f.semantic->refresh();
        a::HybridKnowledgeRetriever hybrid(f.knowledge, f.semantic);
        const auto hits = hybrid.search("recover", 10);
        CTEST_COMPARE(hits.size(), 2);
        // The keyword hit appears in both ranked lists, so reciprocal rank
        // fusion boosts it above the semantic-only hit.
        CTEST_COMPARE(hits.front().sourceId, std::string("keyword"));
        CTEST_COMPARE(hits.back().sourceId, std::string("art"));
        const auto lexical = f.knowledge->search("recover", 5);
        CTEST_CHECK(!lexical.empty()); CTEST_COMPARE(lexical.front().sourceId, std::string("keyword"));
    }
    void cancellationAndBadQueryStopWork() {
        Fixture f; f.knowledge->upsert(source("art", "A painting."));
        CancellationToken token; token.cancel();
        CTEST_THROWS(Error, f.semantic->refresh(token));
        CTEST_THROWS(Error, (void)f.semantic->search("recover", 5, token));
        CTEST_THROWS(Error, (void)f.semantic->search(" ", 5));
        CTEST_THROWS(Error, (void)a::SemanticKnowledgeIndex(f.knowledge, f.embeddings, f.root.join("sources.json")));
    }
    void modelSizedChunksKeepExactUtf8Offsets() {
        Fixture f;
        const auto text = std::string("painting ") + agent_ctest::repeat("가",200);
        f.knowledge->upsert(source("art", text));
        a::SemanticOptions options; options.minimumSimilarity = 0.1;
        options.maxChunkCodeUnits = 64; options.overlapCodeUnits = 8;
        a::SemanticKnowledgeIndex shortChunks(f.knowledge, f.embeddings, f.vectors, options);
        shortChunks.refresh();
        const auto hits = shortChunks.search("recover", 5);
        CTEST_CHECK(!hits.empty());
        for (const auto& hit : hits) {
            CTEST_CHECK(ii::core::utf16_units(hit.text) <= 64);
            CTEST_COMPARE(hit.endByte - hit.startByte, hit.text.size());
            CTEST_COMPARE(text.substr(hit.startByte, hit.endByte - hit.startByte), hit.text);
        }
        CTEST_CHECK(f.embeddings->documents > 1);
    }
    void changingSourcesDuringRefreshCannotPublishMixedVectors() {
        Fixture f; f.knowledge->upsert(source("art", "A painting.")); f.semantic->refresh();
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(f.vectors); CTEST_CHECK(agent_files::openRead(file,filePathForIO)); const auto original = agent_files::read(file,file.size()); file.close();
        f.knowledge->upsert(source("art", "The painting changed."));
        f.embeddings->onDocument = [&] { f.knowledge->upsert(source("other", "A recipe.")); };
        CTEST_THROWS(Error, f.semantic->refresh());
        CTEST_CHECK(agent_files::openRead(file,filePathForIO)); CTEST_COMPARE(agent_files::read(file,file.size()), original); file.close();
        f.semantic->refresh();
        f.embeddings->wrongQueryDimension = true;
        CTEST_THROWS(Error, (void)f.semantic->search("recover", 5));
    }
    void localProviderUsesServiceAndFingerprintsModelConfiguration() {
        Fixture f;
        const auto package = f.root.join("package"); CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(package));
        iiFileProvider::native::Device weights(false); const auto weightsPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(package).join("model.test")); CTEST_CHECK(agent_files::openWrite(weights,weightsPathForIO));
        CTEST_COMPARE(agent_files::write(weights,"fixture"), std::int64_t(7)); weights.close();
        ModelManifest manifest{"local-embed", "test", "test", "none", 128, {"embedding"}, "model.test"};
        iiFileProvider::native::Device metadata(false); const auto metadataPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(package).join("manifest.json")); CTEST_CHECK(agent_files::openWrite(metadata,metadataPathForIO));
        CTEST_CHECK(agent_files::write(metadata,ii::json::serialize(manifestObject(manifest))) > 0); metadata.close();
        ServiceOptions options; options.modelsDirectory = f.root.join("models"); options.keepAliveMs = 300000;
        Service service(options); service.registerRuntime(std::make_shared<LocalRuntime>()).get();
        (void)service.installModel(package).get(); (void)service.loadModel({"model://local-embed", 128}).get();
        a::LocalEmbeddingProvider provider(service, {"model://local-embed", "query: ", "passage: "});
        const auto first = provider.fingerprint(); CTEST_COMPARE(first.size(), 64);
        CTEST_COMPARE(provider.embed("hello", a::EmbeddingPurpose::Query, {})[0], 1.0f);
        CTEST_COMPARE(provider.embed("hello", a::EmbeddingPurpose::Document, {})[1], 1.0f);
        service.unloadModel("model://local-embed").get();
        CTEST_THROWS(Error, (void)provider.fingerprint());
        (void)service.loadModel({"model://local-embed", 128, {{"fixture_config", "changed"}}}).get();
        CTEST_CHECK(provider.fingerprint() != first);
    }
};

int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    SemanticRagTests tests;
    runner.run("semanticMatchesBeyondLexicalAndRetainsProvenance", [&] { tests.semanticMatchesBeyondLexicalAndRetainsProvenance(); });
    runner.run("changesAndModelVersionsRequireRefreshWithoutStaleHits", [&] { tests.changesAndModelVersionsRequireRefreshWithoutStaleHits(); });
    runner.run("invalidEmbeddingsAndDamagedCachesFailClosed", [&] { tests.invalidEmbeddingsAndDamagedCachesFailClosed(); });
    runner.run("hybridIncludesLexicalAndSemanticMatches", [&] { tests.hybridIncludesLexicalAndSemanticMatches(); });
    runner.run("cancellationAndBadQueryStopWork", [&] { tests.cancellationAndBadQueryStopWork(); });
    runner.run("modelSizedChunksKeepExactUtf8Offsets", [&] { tests.modelSizedChunksKeepExactUtf8Offsets(); });
    runner.run("changingSourcesDuringRefreshCannotPublishMixedVectors", [&] { tests.changingSourcesDuringRefreshCannotPublishMixedVectors(); });
    runner.run("localProviderUsesServiceAndFingerprintsModelConfiguration", [&] { tests.localProviderUsesServiceAndFingerprintsModelConfiguration(); });
    return runner.result();
}
