#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <AgentFiles.h>
#include <RequestId.h>
#include "iiMultimodalAgent/agent/Engine.h"
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
namespace {
void put(const std::string& path, const std::string& value) {
    if (!iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent())) throw std::runtime_error("mkdir failed");
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path); if (!agent_files::openWrite(file,filePathForIO) || agent_files::write(file,value) != value.size()) throw std::runtime_error("write failed");
}
}
int main(int argc, char** argv) {
    
    const bool catalog = argc == 4 && std::string(argv[1]) == "--catalog";
    if (argc != 2 && !catalog) return 2;
    try {
        agent_ctest::Workspace root; if (!root.isValid()) return 1;
        const auto models = root.join("Models"), package = models + "/skill-fixture";
        iiFileProvider::fsio::ensureDirectory(package);
        ModelManifest manifest{"skill-fixture", "qwen2", "gguf", "Q4_K_M", 32768, {"text-generation", "chat"}, "model.gguf",
            {{"model.gguf", 491400032, "74a4da8c9fdbcd15bd1f6d01d621410d31c6fc00986f5eb687824e7b93d7a9db"}}};
        std::string source;
        if (catalog) {
            const auto uri = std::string(argv[3]); source = iiFileProvider::fsio::PathInfo(std::string(argv[2])).join(modelId(uri));
            iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(source).join("manifest.json"));
            if (!agent_files::openRead(file,filePathForIO) || file.size() > 1024 * 1024) throw std::runtime_error("Cannot read model manifest");
            manifest = parseModelManifest(ii::json::read_document(agent_files::read(file,file.size())).value_or(ii::json::Item{}).object());
            if (modelUri(manifest.id) != uri) throw std::runtime_error("Model identity mismatch");
            manifest.id = "skill-fixture";
        }
        for (const auto& file : manifest.files) {
            const auto from = catalog ? iiFileProvider::fsio::PathInfo(source).join(file.path) : std::string(argv[1]);
            const auto to = iiFileProvider::fsio::PathInfo(package).join(file.path); iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(to).parent());
            std::filesystem::create_hard_link(from, to);
        }
        put(package + "/manifest.json", ii::json::serialize(manifestObject(manifest)));
        const auto workspace = root.join("workspace");
        put(workspace + "/.claude/skills/inspect/SKILL.md", "---\ndescription: Read a file and return its exact contents.\nargument-hint: '[filename]'\n---\nUse the Read tool to read $0. Then return the exact file contents as your final answer. Do not guess.\n");
        ServiceOptions so; so.modelsDirectory = models;
        if (catalog) so.maxCachedContexts = 1; // Sequential qualification needs only one KV context.
        Service service(so);
        const auto uri = modelUri(manifest.id); ModelLoadRequest load{uri, 8192};
        if (catalog) load.options = {{"enable_thinking", false}, {"tool_grammar", false}};
        std::cout << ii::json::serialize(ii::json::Object{{"qualification", catalog ? "catalog" : "qwen2.5-0.5b"},
            {"max_cached_contexts", so.maxCachedContexts}, {"context_tokens", 8192}, {"load_options", load.options}}).data() << std::endl;
        (void)service.loadModel(load).get();
        auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, workspace);
        for (const auto& tool : registry->definitions()) if (tool.name != "Read") registry->remove(tool.name);
        a::EngineOptions eo{.decision={.enabled=false}}; eo.sessionsDirectory = root.join("sessions"); eo.projectContext.enabled = false; eo.compaction.automatic = false;
        a::Engine engine(std::make_shared<a::ServiceModel>(service), registry, std::make_shared<a::RulePolicy>(), eo);
        for (bool modelInvocation : {false, true}) {
            const auto secret = "SKILL_" + agent_ctest::uniqueSuffix().substr(0,16);
            put(workspace + "/secret.txt", secret);
            auto session = engine.createSession(uri, workspace);
            a::RunRequest request{session.id}; request.generation.temperature = 0; request.generation.maxTokens = catalog ? 2048 : 512; request.maxTurns = 6;
            if (modelInvocation) request.prompt = "First call the Skill tool with skill inspect and args secret.txt. Then follow the loaded skill instructions. Return the exact file contents as your final answer.";
            else { request.skill = "inspect"; request.skillArguments = "secret.txt"; }
            bool read = false, skill = false;
            const auto result = engine.run(request, [&](const a::Event& event) {
                if (event.kind == a::EventKind::ToolStarted) { read |= event.data["name"] == "Read"; skill |= event.data["name"] == "Skill"; }
                if (event.kind != a::EventKind::ModelDelta) std::cout << ii::json::serialize(a::toJson(event)).data() << '\n';
            }).result.get();
            const auto transcript = engine.session(session.id); bool injected = false, observed = false;
            for (const auto& message : transcript.messages) {
                injected |= message.role == a::MessageRole::User && message.metadata.contains("iilocal.skill") && message.text.contains("Read tool to read secret.txt");
                observed |= message.role == a::MessageRole::Tool && !message.isError && message.text.contains(secret);
            }
            const bool passed = result.status == a::RunStatus::Completed && read && injected && observed && result.text.contains(secret)
                && (!modelInvocation || skill) && a::pendingToolCalls(transcript.messages).empty();
            std::cout << ii::json::serialize(ii::json::Object{{"mode", modelInvocation ? "model" : "user"}, {"passed", passed},
                {"read_called", read}, {"skill_called", skill}, {"injected", injected}, {"observed", observed}, {"result", a::toJson(result)}}).data() << std::endl;
            if (!passed) return 1;
        }
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
