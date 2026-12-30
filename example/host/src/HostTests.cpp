#include "Bindings.h"
#include <iiMultimodalAgent>
#include <QtCore/QCoreApplication>
#include <QtCore/QTemporaryDir>
#include <QtCore/QDir>
#include <iostream>
#include <thread>
#include <stdexcept>

namespace {
// The model is deterministic. The command registry, permission checks, state and Core are real.
struct Planner final : iiMultimodalAgent::agent::Model {
    iiMultimodalAgent::agent::ModelReply generate(const iiMultimodalAgent::agent::ModelRequest& request,
                                                  const iiMultimodalAgent::CancellationToken& stop,
                                                  const iiMultimodalAgent::TextCallback&) override {
        if (stop.isCancelled() || request.tools.size() != 1 || request.parallelToolCalls ||
            request.messages.front().content.size() != 2 ||
            !request.messages.front().text.startsWith("Rename") ||
            !request.messages.front().text.contains("pointer") ||
            !request.messages.front().text.contains("touch"))
            throw std::runtime_error("bad model input");
        if (request.messages.size() == 1)
            return {{}, {{"cmd", request.tools.front().name, {{"argument", "Notes"}}}}};
        if (request.messages.last().text != "renamed" || request.messages.last().toolCallId.isEmpty() ||
            request.messages.last().toolCallId != request.messages.at(1).toolCalls.front().id)
            throw std::runtime_error("missing command result");
        return {"saved"};
    }
};
} // namespace

int main(int argc, char** argv) {
    QCoreApplication appHost(argc, argv);
    const auto owner = std::this_thread::get_id();
    namespace a = iiMultimodalAgent::agent;
    namespace app = iiAgentApplicationInterface;
    namespace agent = ii::harness;
    ii::runtime::Runtime core;
    ii::runtime::EventLoop loop;
    app::Runtime application(
        [](const app::AccessRequest& access) { return access.context.principal == "owner"; });
    if (application.add_object({"document.1", "document", "Current document", "Draft"}) != app::Status::ok)
        return 1;
    if (application.add_capability(
            {"document.1", "rename", "Rename", "text", "text", {"document.write"}},
            [](std::string_view name, std::string&) { return name == "Notes"; },
            [&](const app::AgentContext&, std::string_view name) {
                if (std::this_thread::get_id() != owner)
                    throw std::runtime_error("not on owner thread");
                return app::Result{application.update_state("document.1", std::string(name)), "renamed"};
            }) != app::Status::ok)
        return 2;
    Planner planner;
    agent::Config config;
    config.model = example::model(planner, "test-model", "host-context");
    agent::Harness agentHost(core, loop, std::move(config));
    auto command = example::command(application, {"owner"}, {"document.rename", "Rename a document"},
                                    "document.1", "rename", agent::Grant::ask);
    if (agentHost.execute(command).status != agent::Status::ready)
        return 3;
    ii::computer_use::MouseEvent mouse;
    mouse.type = ii::computer_use::MouseEventType::button_down;
    mouse.button = ii::computer_use::MouseButton::left;
    ii::runtime::touch::TouchEvent touch;
    touch.kind = ii::runtime::touch::TouchEventKind::pinch;
    touch.scale = 1.5;
    auto pointer = example::input(mouse);
    if (pointer.data.find("\"x\"") != std::string::npos)
        return 7;
    auto result = agentHost.execute(agent::Start{{{agent::Kind::text, "text/plain", "Rename"},
                                                  {agent::Kind::image, "image/png", "image"},
                                                  {agent::Kind::audio, "audio/wav", "audio"},
                                                  pointer,
                                                  example::input(touch)}});
    if (result.status != agent::Status::waiting ||
        application.object({"owner"}, "document.1")->state != "Draft")
        return 4;
    auto end = agentHost.execute(agent::Resolve{result.pending->ticket, true});
    if (end.status != agent::Status::completed || end.text != "saved" ||
        application.object({"owner"}, "document.1")->state != "Notes")
        return 5;
    // Repeat through the persistent Engine and the same typed application slot. The
    // application is touched exclusively by its host loop, including revalidation.
    QTemporaryDir scratch;
    const auto workspace = scratch.filePath("workspace");
    if (!scratch.isValid() || !QDir().mkpath(workspace) ||
        application.update_state("document.1", "Draft") != app::Status::ok)
        return 10;
    a::EngineOptions options;
    options.sessionsDirectory = scratch.filePath("sessions");
    options.projectContext.enabled = false;
    options.skills.enabled = false;
    options.maxToolCallsPerTurn = 1;
    options.decision.valueUnit = "test";
    options.decision.profiles = {{"run", 10, 1, 0, 0.99L}, {"document.rename", 10, 1, 0, 0.99L}};
    int reviews = 0;
    options.permission = [&](const auto& call, const auto&, const auto&) {
        ++reviews;
        return call.name == "document.rename" && call.arguments["argument"] == "Notes";
    };
    a::Engine engine(std::make_shared<Planner>(), std::make_shared<a::ToolRegistry>(),
                     std::make_shared<a::RulePolicy>(), options);
    auto session = engine.createSession("test-model", workspace);
    auto runtime = std::make_shared<a::RuntimeMount>(core, loop);
    if (runtime->execute(example::onOwner(loop, command)).status != agent::Status::ready)
        return 11;
    std::vector<agent::Input> batch{{agent::Kind::text, "text/plain", "Rename"},
                                    {agent::Kind::image, "image/png", "image"},
                                    {agent::Kind::audio, "audio/wav", "audio"},
                                    pointer,
                                    example::input(touch)};
    auto run = engine.runMounted(a::withInputs({session.id}, batch), runtime);
    while (run.result.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
        loop.poll();
    auto outcome = run.result.get();
    if (outcome.status != a::RunStatus::Completed || outcome.text != "saved" || reviews != 1 ||
        application.object({"owner"}, "document.1")->state != "Notes" ||
        engine.session(session.id).messages.size() != 4) {
        std::cerr << outcome.errorMessage.toStdString() << '\n';
        return 12;
    }
    auto denied = example::command(application, {"guest"}, {"document.rename", "Rename"}, "document.1",
                                   "rename", agent::Grant::allow);
    if (denied.invoke({"Notes", {}, {}}).success)
        return 6;
    if (application.remove_object("document.1") != app::Status::ok ||
        application.add_object({"document.1", "document", "replacement", "Other"}) != app::Status::ok)
        return 8;
    if (command.invoke({"Notes", {}, {}}).success)
        return 9;
    return 0;
}
