#include "../ConsumerWorkspace.h"
#include <iiFileProviderNativeDevice.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <iiMultimodalAgent/agent/Engine.h>
#include <Runtime.h>
#include <iostream>
namespace a = iiMultimodalAgent::agent;
class AppModel final : public a::Model {
public:
    a::ModelReply generate(const a::ModelRequest& input, const iiLocalLLM::CancellationToken& cancellation,
                          const std::function<bool(const std::string&)>&) override {
        cancellation.throwIfCancelled();
        if (input.messages.back().role == a::MessageRole::Tool) return {input.messages.back().text, {}};
        return {{}, {{"consumer-call", "iisacc.app.currentDocument", {}}}};
    }
};
int main(int argc, char** argv) {
    
    try {
        const auto native = iiLocalLLM::createLlamaRuntime({false, 1, true});
        if (!native || native->id() != std::string("llama.cpp")) return 6;
        agent_ctest::Workspace root;
        auto registry = std::make_shared<a::ToolRegistry>();
        a::Tool tool;
        tool.definition = {"iisacc.app.currentDocument", "Read the application's active document", {{"type", "object"}}, {}, true, true};
        tool.definition.metadata = {{"app_id", "iisacc.installed-consumer"}};
        tool.execute = [](const ii::json::Object&, const a::ToolContext&) { return a::ToolResult{"installed document", {}}; };
        registry->add(std::move(tool));
        a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        a::Engine engine(std::make_shared<AppModel>(), registry, std::make_shared<a::RulePolicy>(), options);
        iiFileProvider::native::File::write(iiFileProvider::fsio::path(root.join("AGENTS.md")), "Installed project instructions");
        const auto session = engine.createSession("app-test", root.path());
        if (engine.context(session.id).files.size() != 1 || a::loadProjectContext(root.path()).files.size() != 1) return 5;
        const auto result = engine.run({session.id, "Read my document"}).result.get();
        if (result.status != a::RunStatus::Completed || result.text != "installed document") return 1;
        if (engine.session(session.id).messages.size() != 4) return 2;
        std::cout << "Installed C++ agent model/tool/session ABI linked and executed\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 3; }
}
