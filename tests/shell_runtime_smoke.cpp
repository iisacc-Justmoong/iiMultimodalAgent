#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/ShellTasks.h>
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
int main(int argc, char** argv) {
     const auto args = std::vector<std::string>(argv,argv+argc);
    if (args.size() < 4 || args.size() > 6 || args[1] != "--catalog") return 2;
    bool noThink = false, noGrammar = false;
    for (int n = 4; n < args.size(); ++n) {
        if (args[n] == "--no-think" && !noThink) noThink = true;
        else if (args[n] == "--no-tool-grammar" && !noGrammar) noGrammar = true;
        else return 2;
    }
    try {
        agent_ctest::Workspace root;
        if (!root.isValid()) throw std::runtime_error("Cannot create native shell fixture");
        const auto source = iiFileProvider::fsio::PathInfo(args[2]).join(modelId(args[3])); iiFileProvider::native::Device manifest(false); const auto manifestPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(source).join("manifest.json"));
        if (!agent_files::openRead(manifest,manifestPathForIO) || manifest.size() > 1024 * 1024) throw std::runtime_error("Cannot read model manifest");
        const auto model = parseModelManifest(ii::json::read_document(agent_files::read(manifest,manifest.size())).value_or(ii::json::Item{}).object());
        if (modelUri(model.id) != args[3]) throw std::runtime_error("Model identity mismatch");
        const auto directory = root.join("models/" + model.id); iiFileProvider::fsio::ensureDirectory(directory);
        for (const auto& file : model.files) {
            const auto from = iiFileProvider::fsio::PathInfo(source).join(file.path), to = iiFileProvider::fsio::PathInfo(directory).join(file.path);
            iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(to).parent()); std::error_code error;
            std::filesystem::create_hard_link(from, to, error);
            if (error && !agent_ctest::copy(from, to)) throw std::runtime_error("Cannot provision model fixture");
        }
        iiFileProvider::native::Device copied(false); const auto copiedPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(directory).join("manifest.json"));
        if (!agent_files::openWrite(copied,copiedPathForIO) || agent_files::write(copied,ii::json::serialize(manifestObject(model))) < 1) return 3;
        copied.close();
        const auto workspace = root.join("workspace"); iiFileProvider::fsio::ensureDirectory(workspace);
        const auto secret = "SHELL_" + agent_ctest::uniqueSuffix().substr(0,12);
        iiFileProvider::native::Device observation(false); const auto observationPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(workspace).join("observation.txt"));
        if (!agent_files::openWrite(observation,observationPathForIO) || agent_files::write(observation,secret) < 1) return 4;
        observation.close();
        ServiceOptions so; so.modelsDirectory = root.join("models"); Service service(so);
        ModelLoadRequest load{args[3], 8192}; if (noGrammar) load.options["tool_grammar"] = false;
        service.loadModel(load).get(); // Verifies every pinned manifest file before loading.
        auto shells = std::make_shared<a::ShellTasks>(workspace, root.join("shells"));
        auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, workspace, shells);
        for (const auto* name : {"TaskOutput", "TaskStop", "ShellTaskList"}) {
            auto tool = registry->get(name); tool.definition.deferred = false; registry->remove(name); registry->add(std::move(tool));
        }
        a::EngineOptions eo{.decision={.enabled=false}}; eo.sessionsDirectory = root.join("sessions"); eo.projectContext.enabled = false; eo.compaction.automatic = false;
        auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Default, std::vector<a::PermissionRule>{{"Bash", a::PermissionBehavior::Allow}});
        a::Engine engine(std::make_shared<a::ServiceModel>(service), registry, policy, eo);
        const auto id = engine.createSession(args[3], workspace).id;
        a::RunRequest request{id, "Call Bash once with command \"sleep 0.1; cat observation.txt\" and run_in_background true. "
            "Then call TaskOutput with the returned backgroundTaskId as task_id and block true. "
            "Return only the exact output from TaskOutput after the task completes. Do not use Read or any other tool."};
        if (noThink) request.prompt += " /no_think";
        request.maxTurns = 6; request.generation.maxTokens = 2048;
        request.generation.temperature = noThink ? 0.7 : 0.6; request.generation.topP = noThink ? 0.8 : 0.95;
        request.generation.topK = 20; request.generation.seed = 0;
        const auto result = engine.run(request, [&](const a::Event& event) {
            if (event.kind != a::EventKind::ModelDelta) std::cout << ii::json::serialize(a::toJson(event)).data() << '\n';
        }).result.get();
        const auto jobs = shells->list(id); int starts = 0, reads = 0; bool wrong = false;
        const auto jobId = jobs.empty() ? std::string() : jobs[0].object()["task_id"].text();
        for (const auto& message : engine.session(id).messages) for (const auto& call : message.toolCalls) {
            if (call.name == "Bash" && call.arguments["run_in_background"] == true
                && call.arguments["command"] == "sleep 0.1; cat observation.txt") ++starts;
            else if (call.name == "TaskOutput" && call.arguments["task_id"] == jobId) ++reads;
            else wrong = true;
        }
        if (result.status != a::RunStatus::Completed || !result.text.contains(secret) || result.turns < 3 || starts != 1 || reads < 1 || wrong
            || jobs.size() != 1 || jobs[0].object()["status"] != "completed" || !a::pendingToolCalls(engine.session(id).messages).empty())
            throw std::runtime_error(("Native background execution was not verified: " + result.text + " / " + result.errorMessage));
        std::cout << "Native model started one real background shell, retrieved its output by actual task ID, and answered with an unknown file value.\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
