#include "../ConsumerWorkspace.h"
#include <string>
#include <iiMultimodalAgent/agent/InputQueue.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iostream>
namespace a = iiMultimodalAgent::agent;
class Echo final : public a::Model {
    a::ModelReply generate(const a::ModelRequest& r, const iiLocalLLM::CancellationToken& c,
        const std::function<bool(const std::string&)>&) override { c.throwIfCancelled(); return {r.messages.back().text}; }
};
int main(int argc, char** argv) {
    
    try {
        agent_ctest::Workspace root;
        a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        a::Engine engine(std::make_shared<Echo>(), std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), options);
        const auto id = engine.createSession("consumer", root.path()).id;
        const auto published = engine.enqueueInput(id, {{"text", "installed queue ABI"}})["input"].object();
        a::InputQueue reopened(root.join("sessions/inputs"));
        if (reopened.snapshot(id)["inputs"].array().front().object() != published) return 1;
        bool delivered = false;
        const auto result = engine.runQueued({id, {}}, [&](const a::Event& event) { delivered |= event.kind == a::EventKind::InputDelivered; }).result.get();
        if (!delivered || result.status != a::RunStatus::Completed || result.text != "installed queue ABI"
            || reopened.snapshot(id)["count"].int32() != 0 || engine.session(id).messages.front().id != published["id"].text()) return 2;
        iiLocalLLM::CancellationToken parent; auto operation = iiLocalLLM::CancellationToken::linkedTo(parent);
        operation.cancel(); if (parent.isCancelled()) return 3;
        std::cout << "Installed InputQueue ABI, durable reopen, runQueued, event and linked cancellation verified\n"; return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 4; }
}
