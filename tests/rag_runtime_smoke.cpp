#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/Rag.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iostream>

using namespace iiLocalLLM;
namespace a = iiMultimodalAgent::agent;

int main(int argc, char** argv) {
    
    if (argc != 2) return 2;
    try {
        agent_ctest::Workspace root;
        if (!root.isValid()) throw std::runtime_error("Cannot create fixture directory");
        const iiFileProvider::fsio::PathInfo weights(std::string(argv[1]));
        const auto modelRoot = weights.parent();
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(modelRoot).join("manifest.json"));
        if (!agent_files::openRead(file,filePathForIO) || file.size() > 1024 * 1024)
            throw std::runtime_error("Cannot read the existing model manifest");
        const auto manifest = parseModelManifest(ii::json::read_document(agent_files::read(file,file.size())).value_or(ii::json::Item{}).object());
        if (manifest.id != iiFileProvider::fsio::PathInfo(modelRoot).name())
            throw std::runtime_error("Fixture manifest does not match its catalog directory");
        ServiceOptions options; options.modelsDirectory = iiFileProvider::fsio::PathInfo(modelRoot).parent();
        Service service(options);
        (void)service.loadModel({modelUri(manifest.id), 4096}).get();
        auto index = std::make_shared<a::KnowledgeIndex>(root.join("knowledge.json"));
        index->upsert({"canvas", "Canvas project", "society://canvas/42", "rev-7", "document",
            {{"canvas:42", "The canvas project identifier is KITE-731."}}});
        auto model = std::make_shared<a::ServiceModel>(service);
        a::Rag rag(index, model);
        const auto result = rag.answer("What is the canvas project identifier?", modelUri(manifest.id));
        std::cout << "response=" << result.text << '\n';
        if (result.status != a::RagStatus::Answered || !result.text.contains("KITE-731")
            || result.evidence.size() != 1 || result.usage.generatedTokens <= 0)
            throw std::runtime_error("Model did not return the retrieved identifier with a valid citation");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
