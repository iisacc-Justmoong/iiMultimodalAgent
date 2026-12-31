#include "../ConsumerWorkspace.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <iiMultimodalAgent/agent/Skills.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/Subagents.h>
#include <iostream>
namespace a = iiMultimodalAgent::agent;
class Model final : public a::Model {
    a::ModelReply generate(const a::ModelRequest& r, const iiLocalLLM::CancellationToken&, const iiLocalLLM::TextCallback&) override {
        return {r.messages.back().text, {}};
    }
};
int main(int argc, char** argv) {
    
    try {
        agent_ctest::Workspace root; const auto dir = root.join(".claude/skills/inspect");
        if (!root.isValid() || !iiFileProvider::fsio::ensureDirectory(dir)) return 1;
        const auto path=iiFileProvider::fsio::path(dir + "/SKILL.md");
        iiFileProvider::native::File::write(path,"---\ndescription: Installed skill\n---\nINSTALLED_SKILL $0");
        if (a::discoverSkills(root.path()).skills.size() != 1) return 1;
        a::SkillOptions builtinOptions; builtinOptions.builtins = a::BuiltinSkillPolicy::Enabled;
        const auto builtinCatalog = a::discoverSkills(root.path(), builtinOptions);
        if (builtinCatalog.skills.size() != 2 || builtinCatalog.skills.back().name != "find-iso") return 1;
        if (!a::loadSkill(root.path(), "find-iso", "Debian arm64", "consumer", a::SkillInvocationSource::User,
                          builtinOptions).text.contains("Debian arm64")) return 1;
        a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        a::Engine engine(std::make_shared<Model>(), std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), options);
        const auto session = engine.createSession("fixture", root.path());
        a::RunRequest request{session.id}; request.skill = "inspect"; request.skillArguments = "'consumer value'";
        const auto result = engine.run(request).result.get();
        if (result.status != a::RunStatus::Completed || !result.text.contains("INSTALLED_SKILL consumer value")) return 1;
        if (!engine.session(session.id).messages.front().metadata.contains("iilocal.skill")) return 1;
        agent_ctest::Workspace children; auto model=std::make_shared<Model>(); auto tools=std::make_shared<a::ToolRegistry>();
        auto policy=std::make_shared<a::RulePolicy>(); a::SubagentOptions childOptions;
        childOptions.workingDirectory=root.path();childOptions.stateDirectory=children.join("state");
        auto agents=std::make_shared<a::Subagents>(model,tools,policy,options,childOptions);a::Subagents::attach(options,agents);
        a::Engine forkEngine(model,tools,policy,options);
        iiFileProvider::native::File::write(path,"---\ndescription: Installed fork\ncontext: fork\n---\nFORK_CONSUMER $0");
        if(forkEngine.skills(session.id).skills.front().executionContext!="fork")return 1;
        const auto forked=forkEngine.run(request).result.get();
        if(forked.status!=a::RunStatus::Completed || !forked.text.contains("FORK_CONSUMER consumer value") || forked.sessionId!=session.id)return 1;
        const auto saved=forkEngine.session(session.id);
        if(saved.messages.size()!=4 || !saved.messages.back().metadata.contains("iilocal.skill_fork") || agents->list(session.id).size()!=1)return 1;
        std::cout << "installed skill discovery, ABI, inline and isolated child execution passed\n";
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
