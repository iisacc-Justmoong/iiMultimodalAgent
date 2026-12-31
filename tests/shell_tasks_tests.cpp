#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "ChildFixture.h"
#include "NativeFixture.h"
#include <cstdint>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <chrono>
#include <filesystem>
#include <memory>
#include <AgentFiles.h>
#include <AgentText.h>
#include "iiMultimodalAgent/agent/ShellTasks.h"
#include "CTestSupport.h"
#include "EventWait.h"
#include <future>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
struct Fixture {
    agent_ctest::Workspace root;
    std::shared_ptr<a::ShellTasks> tasks;
    std::shared_ptr<a::ToolRegistry> registry = std::make_shared<a::ToolRegistry>();
    a::ToolContext context;
    explicit Fixture(a::ShellTaskOptions options = {}, bool nested = false) {
        context.sessionId = "session-a"; context.runId = "run-a";
        context.workingDirectory = root.join("workspace"); iiFileProvider::fsio::ensureDirectory(context.workingDirectory);
        tasks = std::make_shared<a::ShellTasks>(context.workingDirectory, root.join(nested ? "workspace/.iilocal-llm/shells" : "state"), options);
        a::registerWorkspaceTools(*registry, context.workingDirectory, tasks);
    }
    a::ToolResult call(std::string name, ii::json::Object args, a::ToolContext c = {}) {
        if (c.sessionId.empty()) c = context;
        a::ToolRunner runner(registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        return runner.run({"call", name, args}, c);
    }
    std::string start(std::string command, int timeout = 30000) {
        auto r = call("Bash", {{"command", command}, {"run_in_background", true}, {"timeout_ms", timeout}});
        if (r.isError) throw std::runtime_error(r.text);
        return r.data["backgroundTaskId"].text();
    }
    ii::json::Object output(std::string id, bool block = true, int timeout = 5000) {
        auto r = call("TaskOutput", {{"task_id", id}, {"block", block}, {"timeout", timeout}});
        if (r.isError) throw std::runtime_error(r.text);
        return r.data;
    }
};
std::string read(const std::string& path) { iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path); if (!agent_files::openRead(f,fPathForIO)) return {}; return agent_files::read(f,f.size()); }
bool executing(const std::string& pid) {
    if (agent_text::decimal<std::int64_t>(pid) < 2) throw std::runtime_error("Invalid process fixture PID");
#ifdef _WIN32
    auto executable = agent_ctest::findProgram("ps");
    if (executable.empty()) {
        const auto shell = agent_ctest::findProgram("sh");
        executable = iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(shell).parent()).join("../usr/bin/ps.exe")).absolute();
    }
    if (!iiFileProvider::fsio::PathInfo(executable).regular()) throw std::runtime_error("Git for Windows ps.exe is required to inspect the MSYS process ID");
    const auto reply=agent_ctest::run(executable, {"-p", std::string(pid)},{},1000);
#else
    const auto reply=agent_ctest::run(agent_ctest::findProgram("ps"), {"-o", "stat=", "-p", std::string(pid)},{},1000);
#endif
    const auto state = ii::core::trim_ascii(reply.output);
#ifdef _WIN32
    return agent_text::Pattern("(?:^|\\n)\\s*" + std::string(pid) + "\\s+")
        .search(std::string(state)).matched();
#else
    return !state.empty() && !state.starts_with('Z');
#endif
}
}
class ShellTaskTests {
public:
    void liveTasksTransferOwnershipWithoutRestartingTheirProcess() {
        try {
        Fixture f;const auto id=f.start("printf $$ > worker.pid; printf before; while [ ! -f release ]; do sleep .02; done; printf after");
        const auto pidPath=f.context.workingDirectory+"/worker.pid";CTEST_WAIT_DEFAULT(!read(pidPath).empty());const auto pid=read(pidPath);
        const auto moved=f.tasks->transferSession(f.context.sessionId,"session-b");CTEST_COMPARE(moved,ii::json::Array{id});
        CTEST_CHECK(f.tasks->list(f.context.sessionId).empty());CTEST_COMPARE(f.tasks->list("session-b").size(),1);CTEST_CHECK(executing(pid));
        CTEST_THROWS(Error,f.tasks->output(f.context.sessionId,id,false));
        iiFileProvider::native::Device release(false); const auto releasePathForIO=iiFileProvider::fsio::path(f.context.workingDirectory+"/release");CTEST_CHECK(agent_files::openWrite(release,releasePathForIO));release.close();
        const auto done=f.tasks->output("session-b",id,true,5000);CTEST_COMPARE(done["task"].object()["output"],"beforeafter");
        CTEST_COMPARE(read(pidPath),pid);const auto output=done["task"].object()["output_file"].text();
        CTEST_CHECK(f.tasks->ownsOutput("session-b",output));CTEST_CHECK(!f.tasks->ownsOutput(f.context.sessionId,output));
        f.tasks->close();a::ShellTasks reopened(f.context.workingDirectory,f.root.join("state"));
        CTEST_COMPARE(reopened.list("session-b").size(),1);CTEST_CHECK(reopened.list(f.context.sessionId).empty());
        CTEST_COMPARE(reopened.output("session-b",id,false)["task"].object()["output"],"beforeafter");
        } catch (const std::exception& error) { agent_ctest::fail(__FILE__, __LINE__, error.what()); }
    }
    void initTestCase() {
#if (!(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)) || TARGET_OS_IPHONE || defined(__ANDROID__)
        agent_ctest::skip("Background shell execution requires a desktop host");
#endif
    }
    void lifecycleOutputAndPersistentHistory() {
        Fixture f; const auto id = f.start("printf 'native-'; sleep 0.15; printf 'background'; printf 'error-stream' >&2");
        CTEST_CHECK(id.starts_with("sh-"));
        const auto done = f.output(id); CTEST_COMPARE(done["retrieval_status"], "success");
        const auto task = done["task"].object(); CTEST_COMPARE(task["status"], "completed"); CTEST_COMPARE(task["exitCode"].int32(-1), 0);
        CTEST_CHECK(task["output"].text().contains("native-background")); CTEST_CHECK(task["output"].text().contains("error-stream"));
        const auto path = task["output_file"].text(); CTEST_CHECK(iiFileProvider::fsio::PathInfo(path).regular());
        CTEST_CHECK(!f.call("Read", {{"path", path}}).isError);
        auto other = f.context; other.sessionId = "session-b";
        CTEST_CHECK(f.call("TaskOutput", {{"task_id", id}}, other).isError);
        CTEST_CHECK(f.call("Read", {{"path", path}}, other).isError);
        CTEST_CHECK(f.call("TaskStop", {{"task_id", id}}).isError);
        f.tasks->close();
        a::ShellTasks reopened(f.context.workingDirectory, f.root.join("state"));
        const auto recovered = reopened.output(f.context.sessionId, id, false, 0, 0, 65536);
        CTEST_COMPARE(recovered["task"].object()["output"], task["output"]);
        CTEST_COMPARE(reopened.list(f.context.sessionId).size(), 1); CTEST_CHECK(reopened.list("session-b").empty());
    }
    void waitCancellationDoesNotStopExecution() {
        Fixture f; const auto id = f.start("printf started; sleep 30");
        CTEST_COMPARE(f.output(id, false)["retrieval_status"], "not_ready");
        CTEST_COMPARE(f.output(id, true, 20)["retrieval_status"], "timeout");
        auto context = f.context; context.cancellation = CancellationToken{};
        auto waiting = std::async(std::launch::async, [&] { return f.call("TaskOutput", {{"task_id", id}, {"timeout", 30000}}, context); });
        context.cancellation.cancel();
        try { auto response = waiting.get(); CTEST_CHECK(response.isError); }
        catch (const Error& error) { CTEST_COMPARE(error.code(), ErrorCode::Cancelled); }
        CTEST_COMPARE(f.output(id, false)["task"].object()["status"], "running");
        const auto stopped = f.call("TaskStop", {{"task_id", id}}); CTEST_CHECK_MESSAGE(!stopped.isError, (stopped.text).c_str());
        CTEST_COMPARE(f.output(id)["task"].object()["status"], "killed");
    }
    void stopsProcessGroupAndShutdownJoins() {
        Fixture f;
        const auto id = f.start("printf '%s' \"$$\" > shell.pid; sleep 30 & printf '%s' \"$!\" > child.pid; wait; printf late > late.txt");
        CTEST_WAIT_VERIFY(agent_text::decimal<std::int64_t>(read(f.root.join("workspace/child.pid"))) > 1, 3000);
        const auto parent = read(f.root.join("workspace/shell.pid")), child = read(f.root.join("workspace/child.pid"));
        CTEST_CHECK(executing(parent)); CTEST_CHECK(executing(child));
        CTEST_CHECK(!f.call("TaskStop", {{"shell_id", id}}).isError);
        CTEST_WAIT_VERIFY(!executing(parent) && !executing(child), 3000);
        CTEST_COMPARE(f.output(id)["task"].object()["status"], "killed");
        CTEST_CHECK(!agent_ctest::exists(f.root.join("workspace/late.txt")));
        const auto second = f.start("sleep 30; printf leaked > leaked.txt");
        f.tasks->close(); CTEST_COMPARE(f.tasks->output(f.context.sessionId, second, false, 0, 0, 1024)["task"].object()["status"], "killed");
        CTEST_CHECK(!agent_ctest::exists(f.root.join("workspace/leaked.txt")));
        CTEST_CHECK(f.call("Bash", {{"command", "printf bad"}, {"run_in_background", true}}).isError);
    }
    void preservesOutputWrittenDuringTermination() {
#ifdef _WIN32
        agent_ctest::skip("Windows job termination is immediate and does not deliver POSIX TERM traps; subtree cleanup is verified separately");
#endif
        Fixture f;
        const auto id = f.start("trap 'printf stopped-log; exit 0' TERM; printf ready > trap.ready; while :; do sleep 30 & wait $!; done");
        CTEST_WAIT_COMPARE_TIMEOUT(read(f.root.join("workspace/trap.ready")), "ready", 3000);
        CTEST_CHECK(!f.call("TaskStop", {{"task_id", id}}).isError);
        const auto task = f.output(id)["task"].object();
        CTEST_COMPARE(task["status"], "killed");
        CTEST_CHECK_MESSAGE(task["output"].text().contains("stopped-log"), (task["output"].text()).c_str());
        CTEST_COMPARE(read(task["output_file"].text()), ii::core::decode_base64(task["output_base64"].text()));
    }
    void timeoutCapacityAndOutputLimit() {
        a::ShellTaskOptions options; options.maxConcurrent = 1; options.maxOutputBytes = 1024;
        Fixture f(options); auto id = f.start("sleep 30");
        CTEST_CHECK(f.call("Bash", {{"command", "printf should-not-start"}, {"run_in_background", true}}).isError);
        CTEST_CHECK(!f.call("TaskStop", {{"task_id", id}}).isError);
        id = f.start("sleep 30", 100);
        auto task = f.output(id)["task"].object(); CTEST_COMPARE(task["status"], "failed"); CTEST_COMPARE(task["error_code"], "timeout");
        id = f.start("while :; do printf 0123456789012345678901234567890123456789; done");
        task = f.output(id)["task"].object(); CTEST_COMPARE(task["error_code"], "resource_limit");
        CTEST_CHECK(read(task["output_file"].text()).size() <= 1024);
        id = f.start("printf failure >&2; exit 7"); task = f.output(id)["task"].object();
        CTEST_COMPARE(task["status"], "failed"); CTEST_COMPARE(task["exitCode"].int32(-1), 7);
    }
    void permissionsAndInputValidationPrecedeStart() {
        Fixture f;
        a::ToolRunner denied(f.registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Plan));
        auto r = denied.run({"x", "Bash", {{"command", "printf forbidden > forbidden.txt"}, {"run_in_background", true}}}, f.context);
        CTEST_CHECK(r.isError); CTEST_CHECK(f.tasks->list(f.context.sessionId).empty());
        CTEST_CHECK(!agent_ctest::exists(f.root.join("workspace/forbidden.txt")));
        CTEST_CHECK(f.call("Bash", {{"command", "echo bad"}, {"run_in_background", "true"}}).isError);
        CTEST_CHECK(f.call("TaskOutput", {{"task_id", "../../etc/passwd"}}).isError);
        CTEST_CHECK(f.call("TaskStop", {}).isError);
        CTEST_CHECK(f.tasks->list(f.context.sessionId).empty());
    }
    void crashDoesNotExposeAnUndefinedExitCode() {
        Fixture f; const auto id = f.start("kill -KILL $$");
        const auto task = f.output(id)["task"].object();
        CTEST_COMPARE(task["status"], "failed"); CTEST_COMPARE(task["error_code"], "runtime_failure");
        CTEST_CHECK(task["exitCode"].null());
    }
    void nestedStateProtectionAndBytePaging() {
        Fixture f({}, true); const auto id = f.start("printf 'private_marker_123456789'");
        const auto task = f.output(id)["task"].object(); const auto output = task["output_file"].text();
        const auto state = iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(output).parent()).join("state.json");
        CTEST_CHECK(f.call("Read", {{"path", state}}).isError);
        CTEST_CHECK(f.call("Grep", {{"pattern", "private_marker"}}).data["matches"].array().empty());
        auto other = f.context; other.sessionId = "another";
        CTEST_CHECK(f.call("Read", {{"path", output}}, other).isError);
        const auto page = f.tasks->output(f.context.sessionId, id, false, 0, 8, 6)["task"].object();
        CTEST_COMPARE(page["output"], "marker"); CTEST_COMPARE(page["next_offset"].int32(), 14); CTEST_CHECK(page["has_more"].flag());
    }
    void recoveryDoesNotReplayAndRejectsCorruptState() {
        Fixture f; const auto id = f.start("printf once >> invocation-count; printf saved-output");
        auto task = f.output(id)["task"].object(); f.tasks->close();
        const auto path = iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(task["output_file"].text()).parent()).join("state.json");
        auto metadata = ii::json::read_document(read(path)).value_or(ii::json::Item{}).object(); metadata["status"] = "running";
        metadata["finished_at"] = nullptr; metadata["exitCode"] = nullptr;
        auto write = [&] { iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path); CTEST_CHECK(agent_files::openWrite(file,filePathForIO)); agent_files::write(file,ii::json::serialize(metadata)); };
        write();
        { a::ShellTasks recovered(f.context.workingDirectory, f.root.join("state"));
          task = recovered.output(f.context.sessionId, id, false, 0, 0, 1024)["task"].object();
          CTEST_COMPARE(task["status"], "interrupted"); CTEST_COMPARE(task["error_code"], "host_interrupted");
          CTEST_COMPARE(task["output"], "saved-output"); }
        CTEST_COMPARE(read(f.root.join("workspace/invocation-count")), std::string("once"));
        metadata = ii::json::read_document(read(path)).value_or(ii::json::Item{}).object(); metadata["exitCode"] = "not-an-integer"; write();
        CTEST_THROWS(Error, a::ShellTasks(f.context.workingDirectory, f.root.join("state")));
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    ShellTaskTests tests;
    try { tests.initTestCase(); }
    catch (const agent_ctest::SkippedCase& skipped) { std::cerr << "initTestCase: skipped: " << skipped.reason << '\n'; return 77; }
    catch (const std::exception& error) { std::cerr << "initTestCase: " << error.what() << '\n'; return 1; }
    catch (...) { std::cerr << "initTestCase: unexpected exception\n"; return 1; }
    runner.run("liveTasksTransferOwnershipWithoutRestartingTheirProcess", [&] { tests.liveTasksTransferOwnershipWithoutRestartingTheirProcess(); });
    runner.run("lifecycleOutputAndPersistentHistory", [&] { tests.lifecycleOutputAndPersistentHistory(); });
    runner.run("waitCancellationDoesNotStopExecution", [&] { tests.waitCancellationDoesNotStopExecution(); });
    runner.run("stopsProcessGroupAndShutdownJoins", [&] { tests.stopsProcessGroupAndShutdownJoins(); });
    runner.run("preservesOutputWrittenDuringTermination", [&] { tests.preservesOutputWrittenDuringTermination(); });
    runner.run("timeoutCapacityAndOutputLimit", [&] { tests.timeoutCapacityAndOutputLimit(); });
    runner.run("permissionsAndInputValidationPrecedeStart", [&] { tests.permissionsAndInputValidationPrecedeStart(); });
    runner.run("crashDoesNotExposeAnUndefinedExitCode", [&] { tests.crashDoesNotExposeAnUndefinedExitCode(); });
    runner.run("nestedStateProtectionAndBytePaging", [&] { tests.nestedStateProtectionAndBytePaging(); });
    runner.run("recoveryDoesNotReplayAndRejectsCorruptState", [&] { tests.recoveryDoesNotReplayAndRejectsCorruptState(); });
    return runner.result();
}
