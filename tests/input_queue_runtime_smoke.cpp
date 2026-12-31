#include "NativeFixture.h"
#include <cstdint>
#include <AgentText.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <filesystem>
#include <iostream>
#include <limits>
#include <thread>
#include <cerrno>
#include <signal.h>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
void require(bool value, const std::string& message) { if (!value) throw std::runtime_error(message); }
void write(const std::string& path, const std::string& text) {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path); require(agent_files::openWrite(file,filePathForIO) && agent_files::write(file,text) == text.size(), "Cannot create input fixture");
}
std::string read(const std::string& path) { iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path); return agent_files::openRead(file,filePathForIO) ? agent_files::read(file,file.size()) : std::string(); }
std::string secret() { return "INPUT_" + agent_ctest::uniqueSuffix().substr(0,12); }
}
int main(int argc, char** argv) {
     const auto args = std::vector<std::string>(argv,argv+argc);
    if (args.size() != 4 || args[1] != "--catalog") return 2;
    try {
        agent_ctest::Workspace root;
        require(root.isValid(), "Cannot create native input fixture");
        const auto source = iiFileProvider::fsio::PathInfo(args[2]).join(modelId(args[3])); iiFileProvider::native::Device manifest(false); const auto manifestPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(source).join("manifest.json"));
        require(agent_files::openRead(manifest,manifestPathForIO) && manifest.size() <= 1024 * 1024, "Cannot read model manifest");
        const auto model = parseModelManifest(ii::json::read_document(agent_files::read(manifest,manifest.size())).value_or(ii::json::Item{}).object());
        require(modelUri(model.id) == args[3], "Model identity mismatch");
        const auto directory = root.join("models/" + model.id); iiFileProvider::fsio::ensureDirectory(directory);
        for (const auto& file : model.files) {
            const auto from = iiFileProvider::fsio::PathInfo(source).join(file.path), to = iiFileProvider::fsio::PathInfo(directory).join(file.path);
            iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(to).parent()); std::error_code error;
            std::filesystem::create_hard_link(from, to, error);
            require(!error || agent_ctest::copy(from, to), "Cannot provision model fixture");
        }
        write(iiFileProvider::fsio::PathInfo(directory).join("manifest.json"), std::string(ii::json::serialize(manifestObject(model))));
        const auto workspace = root.join("workspace"); iiFileProvider::fsio::ensureDirectory(workspace);
        const auto first = secret(), next = secret(), urgent = secret();
        write(iiFileProvider::fsio::PathInfo(workspace).join("first.txt"), first); write(iiFileProvider::fsio::PathInfo(workspace).join("next.txt"), next);
        write(iiFileProvider::fsio::PathInfo(workspace).join("urgent.txt"), urgent);
        ServiceOptions so; so.modelsDirectory = root.join("models"); Service service(so);
        ModelLoadRequest load{args[3], 8192}; load.options = {{"tool_grammar", false}, {"enable_thinking", false}};
        service.loadModel(load).get();
        auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, workspace);
        a::EngineOptions eo{.decision={.enabled=false}}; eo.sessionsDirectory = root.join("sessions"); eo.projectContext.enabled = false; eo.compaction.automatic = false;
        auto policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Default, std::vector<a::PermissionRule>{{"Bash", a::PermissionBehavior::Allow}});
        a::Engine engine(std::make_shared<a::ServiceModel>(service), registry, policy, eo);
        auto request = [&](const std::string& id, const std::string& prompt) {
            a::RunRequest value{id, prompt}; value.maxTurns = 6; value.generation.maxTokens = 2048;
            value.generation.temperature = 0.7; value.generation.topP = 0.8; value.generation.topK = 20; value.generation.seed = 0; return value;
        };
        const auto log = [](const a::Event& event) {
            if (event.kind != a::EventKind::ModelDelta) std::cout << ii::json::serialize(a::toJson(event)).data() << std::endl;
        };
        const auto nextId = engine.createSession(args[3], workspace).id; bool published = false;
        const auto nextResult = engine.run(request(nextId, "Use Read to read first.txt and return only its exact contents."), [&](const a::Event& event) {
            log(event);
            if (event.kind == a::EventKind::ToolFinished && !published) {
                published = true; engine.enqueueInput(nextId, {{"text", "Now use Read to read next.txt and return only its exact contents."}, {"priority", "next"}});
            }
        }).result.get();
        const auto nextMessages = engine.session(nextId).messages; int firstReads = 0, nextReads = 0, delivered = 0;
        for (const auto& message : nextMessages) {
            if (message.metadata.contains("iilocal.input")) ++delivered;
            for (const auto& call : message.toolCalls) if (call.name == "Read") {
                if (call.arguments["path"] == "first.txt") ++firstReads;
                if (call.arguments["path"] == "next.txt") ++nextReads;
            }
        }
        const bool nextExact = nextResult.text == next, nextPaired = a::pendingToolCalls(nextMessages).empty();
        const bool nextEmpty = engine.queuedInputs(nextId)["count"].int32() == 0;
        const bool nextVerified = nextResult.status == a::RunStatus::Completed && nextExact && firstReads == 1 && nextReads == 1
            && delivered == 1 && nextPaired && nextEmpty;
        std::cout << ii::json::serialize(ii::json::Object{{"phase", "next"}, {"verified", nextVerified}, {"first_reads", firstReads},
            {"value_exact", nextExact}, {"history_paired", nextPaired}, {"queue_empty", nextEmpty},
            {"next_reads", nextReads}, {"delivered", delivered}, {"expected", next}, {"result", a::toJson(nextResult)}}).data() << std::endl;
        const auto nowId = engine.createSession(args[3], workspace).id;
        const std::string command = "printf '%s' $$ > shell.pid; printf ready > waiting.txt; sleep 30; printf survived > should-not-exist.txt";
        auto run = engine.run(request(nowId, "Call Bash exactly once with command \"" + command
            + "\" and timeout_ms 60000. Wait for the result. Do not read files until instructed."), log);
        const auto ready = iiFileProvider::fsio::PathInfo(workspace).join("waiting.txt"); const auto deadline = std::chrono::steady_clock::now() + 180s;
        while (read(ready) != "ready" && run.result.wait_for(0ms) != std::future_status::ready && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        if (read(ready) != "ready") { run.cancellation.cancel(); const auto failed = run.result.get(); throw std::runtime_error(("Native shell did not become ready: " + failed.text + " / " + failed.errorMessage)); }
        bool validPid = false; const auto pid = agent_text::decimal<std::int64_t>(read(iiFileProvider::fsio::PathInfo(workspace).join("shell.pid")),&validPid);
        try {
            require(validPid && pid > 1 && pid <= std::numeric_limits<pid_t>::max(), "Invalid live shell PID");
            require(::kill(pid_t(pid), 0) == 0, "Shell was not live before urgent input");
            engine.enqueueInput(nowId, {{"text", "Stop waiting. Do not repeat the interrupted command. Use Read to read urgent.txt and return only its exact contents."}, {"priority", "now"}});
        } catch (...) { run.cancellation.cancel(); run.result.wait(); throw; }
        if (run.result.wait_for(180s) != std::future_status::ready) { run.cancellation.cancel(); run.result.wait(); throw std::runtime_error("Urgent continuation timed out"); }
        const auto nowResult = run.result.get(); const auto nowMessages = engine.session(nowId).messages;
        int bashCalls = 0, urgentReads = 0, interrupted = 0;
        for (const auto& message : nowMessages) {
            if (message.role == a::MessageRole::Tool && message.isError && message.data["interrupted"] == true) ++interrupted;
            for (const auto& call : message.toolCalls) {
                if (call.name == "Bash") { ++bashCalls; require(call.arguments["command"] == command, "Model changed the shell command"); }
                if (call.name == "Read" && call.arguments["path"] == "urgent.txt") ++urgentReads;
            }
        }
        const bool shellGone = ::kill(pid_t(pid), 0) == -1 && errno == ESRCH;
        const bool nowExact = nowResult.text == urgent, nowPaired = a::pendingToolCalls(nowMessages).empty();
        const bool nowEmpty = engine.queuedInputs(nowId)["count"].int32() == 0, rootLive = !run.cancellation.isCancelled();
        const bool noLaterSideEffect = !agent_ctest::exists(iiFileProvider::fsio::PathInfo(workspace).join("should-not-exist.txt"));
        const bool nowVerified = nowResult.status == a::RunStatus::Completed && nowExact && rootLive
            && bashCalls == 1 && urgentReads == 1 && interrupted == 1 && nowPaired && shellGone && noLaterSideEffect && nowEmpty;
        std::cout << ii::json::serialize(ii::json::Object{{"phase", "now"}, {"verified", nowVerified}, {"bash_calls", bashCalls},
            {"value_exact", nowExact}, {"history_paired", nowPaired}, {"queue_empty", nowEmpty},
            {"root_not_cancelled", rootLive}, {"no_later_side_effect", noLaterSideEffect},
            {"urgent_reads", urgentReads}, {"interrupted", interrupted}, {"shell_gone", shellGone}, {"expected", urgent},
            {"result", a::toJson(nowResult)}}).data() << std::endl;
        require(nextVerified && nowVerified, "Native input acceptance failed; see the separate next/now phase records");
        std::cout << "Native input queue verified next delivery, one real interrupted shell, paired tool history, and exact unknown file answers.\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
