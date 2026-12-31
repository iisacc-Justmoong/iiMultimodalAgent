#include "../ConsumerWorkspace.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <iiLocalLLM.h>
#include <iostream>

int main(int argc, char** argv)
{
    
    iiLocalLLM::ParameterObject training("trl.GRPOConfig");
    training.set("learning_rate", 0.0002);
    training.set("per_device_train_batch_size", 2);
    iiLocalLLM::ControlParameters parameters;
    parameters.set(training);
    if (iiLocalLLM::ControlParameters::fromJson(parameters.toJson()).toJson() != parameters.toJson()) return 18;
    const auto generation = iiLocalLLM::generationOptionsFromJson({{"min_p",.05},{"frequency_penalty",.1}});
    if (generation.minP != .05 || generation.frequencyPenalty != .1) return 19;
    agent_ctest::Workspace storage;
    if (!storage.isValid()) return 4;
    const auto bundle = storage.join(std::string("bundle"));
    if (!iiFileProvider::fsio::ensureDirectory(bundle)) return 5;
    const auto manifest = iiLocalLLM::parseModelManifest({
        {"id", "consumer"}, {"architecture", "fixture"}, {"format", "gguf"},
        {"quantization", "none"}, {"context_length", 512}, {"capabilities", ii::json::Array{"chat"}}
    });
    const auto write = [](const std::string& path, const std::string& bytes) {
        iiFileProvider::native::File::write(iiFileProvider::fsio::path(path),bytes);
        return true;
    };
    if (!write(iiFileProvider::fsio::PathInfo(bundle).join("manifest.json"), ii::json::serialize(iiLocalLLM::manifestObject(manifest)))
        || !write(iiFileProvider::fsio::PathInfo(bundle).join("model.gguf"), std::string("GGUF-catalog-fixture"))) return 6;
    const auto uri = iiLocalLLM::modelUri(manifest.id);
    const auto root = storage.join(std::string("Models"));
    {
        iiLocalLLM::ModelCatalog catalog(root);
        const auto installed = catalog.install(bundle);
        if (installed.uri != uri || !catalog.verify(uri).valid || catalog.resolve(uri).entryPath.empty()) return 7;
    }
    iiLocalLLM::ServiceOptions options;
    options.modelsDirectory = root;
    iiLocalLLM::Service service(options);
    if (service.hardware().cpuArchitecture.empty()) return 3;
    const auto stats = service.stats().get();
    if (!stats.memoryBudgetBytes || iiLocalLLM::parseKeepAlive("5m") != 300000
        || iiLocalLLM::MemoryEstimate{1, 2, 3}.totalBytes() != 6 || !service.models().get().empty()) return 14;
    iiLocalLLM::LocalIpcServer ipc(service);
    iiLocalLLM::HttpApiServer http(service);
    if (!http.listen() || !http.port()) return 12;
    if (stats.loadedModels != 0 || stats.cachedContexts != 0) return 1;
    const auto listing = service.installedModels().get();
    if (service.pullModel(uri).result.get().uri != uri) return 15; // Existing installed bundle; no network.
    for (const auto* alias : {"qwen3:8b", "qwen2.5:0.5b"}) {
        try {
            (void)service.resolveModel(alias).get();
            return 16;
        } catch (const iiLocalLLM::Error& error) {
            if (error.code() != iiLocalLLM::ErrorCode::NotFound) return 17; // Bundled alias resolves, model is not installed.
        }
    }
    if (listing.models.size() != 1 || !listing.issues.empty()
        || service.resolveModel(uri).get().uri != uri || !service.verifyModel(uri).get().valid) return 8;
    try {
        (void)service.loadModel({"models/model.gguf"}).get();
        return 9;
    } catch (const iiLocalLLM::Error& error) {
        if (error.code() != iiLocalLLM::ErrorCode::InvalidArgument) return 10;
    }
    const auto missing = service.chat({"missing", "hello", {}}).result.get();
    if (missing.errorCode != iiLocalLLM::ErrorCode::NotFound) return 2;
    const auto invalid = service.complete({"/model.gguf", {{iiLocalLLM::Role::User, "hello"}}, {}}).result.get();
    if (invalid.errorCode != iiLocalLLM::ErrorCode::InvalidArgument) return 13;
    http.close();
    service.removeModel(uri).get();
    if (!service.installedModels().get().models.empty() || !agent_ctest::exists(iiFileProvider::fsio::PathInfo(bundle).join("model.gguf"))) return 11;
    std::cout << "Installed manifest/catalog/URI/pull/residency/service/runtime/IPC/HTTP API linked and executed\n";
    return 0;
}
