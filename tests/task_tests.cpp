#include "ChildFixture.h"
#include "NativeFixture.h"
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <AgentFiles.h>
#include "native_link.h"
#include "iiMultimodalAgent/agent/TaskStore.h"
#include "iiMultimodalAgent/agent/Engine.h"
#include "CTestSupport.h"
#include "EventWait.h"
#include <iostream>
#include <atomic>
#include <future>
#include <thread>
#include <set>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
ii::json::Object create(a::TaskStore& s, const std::string& board, const std::string& subject = "Build application") {
    return s.execute(board, "TaskCreate", {{"subject", subject}, {"description", "Build and verify the application"}}).data;
}
template<class F> void fails(F fn, ErrorCode code = ErrorCode::InvalidArgument) {
    try { fn(); agent_ctest::fail(__FILE__, __LINE__, "Expected task error"); } catch (const Error& e) { CTEST_COMPARE(e.code(), code); }
}
class Model final : public a::Model {
public:
    std::vector<a::ModelRequest> requests;
    std::vector<a::ModelReply> replies;
    a::ModelReply generate(const a::ModelRequest& request, const CancellationToken&, const TextCallback&) override {
        requests.push_back(request); if (replies.empty()) return {"done", {}}; return agent_ctest::consume(replies);
    }
};
}
class TaskTests {
public:
#ifdef _WIN32
    void nativeLockSharingWaitsWithoutLosingTaskState() {
        agent_ctest::Workspace root;
        a::TaskStore store(root.join("tasks")); create(store,"one");
        const auto path=root.join("tasks/one/board.lock").toStdWString();
        // Delete on close avoids a second close/delete race with iiFileProvider::native::FileLease's
        // probes while guaranteeing the native handle denies lock acquisition.
        const auto handle=CreateFileW(path.c_str(),GENERIC_READ|GENERIC_WRITE|DELETE,
            0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
        CTEST_CHECK(handle!=INVALID_HANDLE_VALUE);
        std::atomic_bool released=false;
        std::jthread release([&,handle] { std::this_thread::sleep_for(100ms); released=true; CloseHandle(handle); });
        try { create(store,"one","After deletion"); }
        catch(const Error& error) { agent_ctest::fail(__FILE__, __LINE__, error.what()); }
        CTEST_CHECK(released.load());
        release.join();
        const auto board=store.snapshot("one");
        CTEST_COMPARE(board["revision"].int32(),2); CTEST_COMPARE(board["tasks"].array().size(),2);
    }
    void nativeLockSharingCanBeCancelled() {
        agent_ctest::Workspace root;
        a::TaskStore store(root.join("tasks")); create(store,"one");
        const auto path=root.join("tasks/one/board.lock").toStdWString();
        const auto handle=CreateFileW(path.c_str(),GENERIC_READ|GENERIC_WRITE|DELETE,
            0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
        CTEST_CHECK(handle!=INVALID_HANDLE_VALUE);
        CancellationToken token;
        std::jthread cancel([&] { std::this_thread::sleep_for(50ms); token.cancel(); });
        bool cancelled=false; std::string observed="Lock acquisition completed before cancellation";
        try { store.snapshot("one",token); }
        catch(const Error& error) { cancelled=error.code()==ErrorCode::Cancelled; observed=std::string(error.what()); }
        cancel.join(); CloseHandle(handle); CTEST_CHECK_MESSAGE(cancelled,(observed).c_str());
        CTEST_COMPARE(store.snapshot("one")["revision"].int32(),1);
    }
    void atomicTaskPublicationWaitsForAReader() {
        agent_ctest::Workspace root;
        a::TaskStore store(root.join("tasks")); create(store,"one");
        const auto path=root.join("tasks/one/board.json").toStdWString();
        const auto handle=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,
            nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        CTEST_CHECK(handle!=INVALID_HANDLE_VALUE);
        std::jthread release([handle] { std::this_thread::sleep_for(100ms); CloseHandle(handle); });
        try { create(store,"one","After reader"); }
        catch(const Error& error) { agent_ctest::fail(__FILE__, __LINE__, error.what()); }
        release.join(); CTEST_COMPARE(store.snapshot("one")["revision"].int32(),2);
    }
    void persistentTaskSharingFailurePreservesTheOriginalBoard() {
        agent_ctest::Workspace root; a::TaskStoreOptions options; options.lockTimeoutMs=100;
        a::TaskStore store(root.join("tasks"),options); create(store,"one");
        const auto before=store.snapshot("one");
        const auto path=root.join("tasks/one/board.json").toStdWString();
        const auto handle=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,
            nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        CTEST_CHECK(handle!=INVALID_HANDLE_VALUE);
        bool rejected=false;
        try { create(store,"one","Must not be published"); }
        catch(const Error& error) { rejected=error.code()==ErrorCode::StorageFailure; }
        CloseHandle(handle); CTEST_CHECK(rejected); CTEST_COMPARE(store.snapshot("one"),before);
    }
    void taskPublicationCanBeCancelledWithoutChangingTheBoard() {
        agent_ctest::Workspace root;
        a::TaskStore store(root.join("tasks")); create(store,"one");
        const auto before=store.snapshot("one");
        const auto path=root.join("tasks/one/board.json").toStdWString();
        const auto handle=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,
            nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        CTEST_CHECK(handle!=INVALID_HANDLE_VALUE);
        CancellationToken token;
        std::jthread cancel([&] { std::this_thread::sleep_for(50ms); token.cancel(); });
        bool cancelled=false;
        try { store.execute("one","TaskCreate",{{"subject","Cancelled"},{"description","Must not publish"}},token); }
        catch(const Error& error) { cancelled=error.code()==ErrorCode::Cancelled; }
        cancel.join(); CloseHandle(handle); CTEST_CHECK(cancelled); CTEST_COMPARE(store.snapshot("one"),before);
    }
#endif
    void retiredNamespaceCannotBeRecreatedByStaleOwners() {
        agent_ctest::Workspace root;a::TaskStore first(root.join("tasks")),stale(root.join("tasks"));
        create(first,"team");first.retire("team");
        CTEST_CHECK(!agent_ctest::exists(root.join("tasks/team/board.json")));
        fails([&]{stale.snapshot("team");},ErrorCode::NotFound);
        fails([&]{create(stale,"team");},ErrorCode::NotFound);
        first.retire("team");CTEST_CHECK(stale.snapshot("new-team")["tasks"].array().empty());
        CTEST_CHECK(agent_ctest::remove(root.join("tasks/team/retired.json")));
        CTEST_CHECK(createNativeTestLink(root.join("absent"),root.join("tasks/team/retired.json")));
        fails([&]{stale.snapshot("team");},ErrorCode::StorageFailure);
    }
    void verificationCanReadTheBoardBeforePublication() {
        agent_ctest::Workspace root; a::TaskStoreOptions options; options.lockTimeoutMs=150;
        a::TaskStore store(root.join("tasks"),options);create(store,"s","EXISTING");
        bool inspected=false;
        try {
            const auto output=store.execute("s","TaskCreate",{{"subject","PENDING"},{"description","verify before commit"}}, {},
                [&](const a::TaskChange&,const CancellationToken& token) {
                    const auto list=store.execute("s","TaskList",{},token).data;
                    inspected=list["total"]==1&&list["tasks"].array().front().object()["subject"]=="EXISTING";
                });
            CTEST_COMPARE(output.data["revision"].int32(),2);
        } catch(const Error& error) {agent_ctest::fail(__FILE__, __LINE__, error.what());}
        CTEST_CHECK(inspected);CTEST_COMPARE(store.snapshot("s")["tasks"].array().size(),2);
    }
    void verificationSideEffectsCannotBeOverwrittenByAStaleCommit() {
        agent_ctest::Workspace root;a::TaskStoreOptions options;options.lockTimeoutMs=150;
        a::TaskStore store(root.join("tasks"),options);create(store,"s","EXISTING");int calls=0;
        fails([&] {store.execute("s","TaskCreate",{{"subject","STALE"},{"description","must not overwrite"}}, {},
            [&](const a::TaskChange&,const CancellationToken& token) {
                ++calls;store.execute("s","TaskUpdate",{{"taskId","1"},{"subject","VERIFIED_UPDATE"}},token);
            });},ErrorCode::AlreadyExists);
        CTEST_COMPARE(calls,1);const auto board=store.snapshot("s");CTEST_COMPARE(board["revision"].int32(),2);
        CTEST_COMPARE(board["tasks"].array().size(),1);CTEST_COMPARE(board["tasks"].array().front().object()["subject"],"VERIFIED_UPDATE");
    }
    void persistentLifecycleAndDependencies() {
        agent_ctest::Workspace root; a::TaskStore store(root.join("tasks"));
        const auto one = create(store, "session"); CTEST_COMPARE(one["task"].object()["id"], "1");
        CTEST_COMPARE(one["revision"].int32(), 1);
        create(store, "session", "Package application");
        store.execute("session", "TaskUpdate", {{"taskId", "2"}, {"addBlockedBy", ii::json::Array{"1"}},
            {"metadata", ii::json::Object{{"priority", 3}, {"nested", ii::json::Object{{"value", true}}}}}});
        auto board = store.snapshot("session");
        CTEST_COMPARE(board["tasks"].array()[0].object()["blocks"].array(), ii::json::Array{"2"});
        fails([&] { store.execute("session", "TaskUpdate", {{"taskId", "1"}, {"addBlockedBy", ii::json::Array{"2"}}}); });
        CTEST_COMPARE(store.snapshot("session"), board);
        const auto blocked = store.execute("session", "TaskClaim", {{"taskId", "2"}, {"owner", "builder"}});
        CTEST_CHECK(!blocked.data["success"].flag()); CTEST_COMPARE(blocked.data["reason"], "blocked");
        store.execute("session", "TaskUpdate", {{"taskId", "1"}, {"status", "completed"}});
        CTEST_CHECK(store.execute("session", "TaskClaim", {{"taskId", "2"}, {"owner", "builder"}}).data["success"].flag());
        auto listed = store.execute("session", "TaskList", {{"limit", 1}}).data;
        CTEST_COMPARE(listed["tasks"].array().size(), 1); CTEST_COMPARE(listed["nextOffset"].int32(), 1);
        auto task = store.execute("session", "TaskGet", {{"taskId", "2"}}).data["task"].object();
        CTEST_COMPARE(task["status"], "in_progress"); CTEST_COMPARE(task["blockedBy"].array(), ii::json::Array{"1"});
        CTEST_CHECK(task["unresolvedBlockedBy"].array().empty());
        store.execute("session", "TaskUpdate", {{"taskId", "2"}, {"metadata", ii::json::Object{{"priority", nullptr}}}});
        task = store.execute("session", "TaskGet", {{"taskId", "2"}}).data["task"].object();
        CTEST_CHECK(!task["metadata"].object().contains("priority")); CTEST_CHECK(task["metadata"].object().contains("nested"));
        store.execute("session", "TaskUpdate", {{"taskId", "1"}, {"status", "deleted"}});
        CTEST_CHECK(store.execute("session", "TaskGet", {{"taskId", "2"}}).data["task"].object()["blockedBy"].array().empty());
        a::TaskStore reopened(root.join("tasks")); CTEST_COMPARE(reopened.snapshot("session"), store.snapshot("session"));
        CTEST_COMPARE(create(reopened, "session")["task"].object()["id"], "3");
        CTEST_CHECK(reopened.snapshot("another")["tasks"].array().empty());
    }
    void validationTransactionsAndHooks() {
        agent_ctest::Workspace root; a::TaskStore store(root.join("tasks")); create(store, "a");
        auto before = store.snapshot("a");
        for (const auto& invalid : std::vector<ii::json::Object>{
            {{"taskId", "1"}, {"status", "bogus"}},
            {{"taskId", "1"}, {"addBlocks", ii::json::Array{"missing"}}},
            {{"taskId", "1"}, {"addBlocks", ii::json::Array{"1"}}},
            {{"taskId", "1"}, {"owner", 3}},
            {{"taskId", "1"}, {"status", "deleted"}, {"subject", "Ambiguous deletion"}},
            {{"taskId", "1"}, {"expectedRevision", 0}}
        }) {
            CTEST_THROWS(Error, store.execute("a", "TaskUpdate", invalid));
            CTEST_COMPARE(store.snapshot("a"), before);
        }
        fails([&] { create(store, "../escape"); });
        fails([&] { store.execute("a", "TaskList", {{"limit", 101}}); });
        fails([&] { store.execute("a", "TaskCreate", {{"subject", ""}, {"description", "x"}}); });
        int invoked = 0; bool statusMatched = false;
        a::TaskCommitCallback veto = [&](const a::TaskChange& change, const CancellationToken&) {
            ++invoked; statusMatched = change.after["status"] == "completed";
            throw Error(ErrorCode::InvalidArgument, "Verification is missing");
        };
        fails([&] { store.execute("a", "TaskUpdate", {{"taskId", "1"}, {"status", "completed"}}, {}, veto); });
        CTEST_COMPARE(invoked, 1); CTEST_CHECK(statusMatched); CTEST_COMPARE(store.snapshot("a"), before);
        store.execute("a", "TaskUpdate", {{"taskId", "1"}, {"subject", "Build application"}});
        CTEST_COMPARE(store.snapshot("a"), before); // A no-op preserves revision and persisted content.
        CancellationToken cancelled; cancelled.cancel();
        fails([&] { store.execute("a", "TaskCreate", {{"subject", "x"}, {"description", "x"}}, cancelled); }, ErrorCode::Cancelled);
        CTEST_COMPARE(store.snapshot("a"), before);
    }
    void concurrentCreationAndAtomicClaim() {
        agent_ctest::Workspace root;
        a::TaskStoreOptions options; options.lockTimeoutMs = 15000;
        auto store = std::make_shared<a::TaskStore>(root.join("tasks"), options);
        std::vector<std::future<std::string>> creates;
        for (int n = 0; n < 16; ++n) creates.emplace_back(std::async(std::launch::async, [&, n] {
            a::TaskStore independent(root.join("tasks"), options);
            return create(independent, "shared", std::to_string(n))["task"].object()["id"].text();
        }));
        std::set<std::string> ids; std::vector<std::string> failures;
        for (auto& result : creates) {
            try { ids.insert(result.get()); }
            catch (const std::exception& error) { failures.push_back(std::string(error.what())); }
        }
        CTEST_CHECK_MESSAGE(failures.empty(),(ii::core::join_fields(failures, '\n')).c_str());
        CTEST_COMPARE(ids.size(), size_t(16)); CTEST_COMPARE(store->snapshot("shared")["revision"].int32(), 16);
        std::vector<std::future<bool>> claims;
        for (int n = 0; n < 12; ++n) claims.emplace_back(std::async(std::launch::async, [&, n] {
            return store->execute("shared", "TaskClaim", {{"taskId", "1"}, {"owner", "agent-" + std::to_string(n)}}).data["success"].flag();
        }));
        int won = 0;
        for (auto& result : claims) {
            try { if (result.get()) ++won; }
            catch (const std::exception& error) { failures.push_back(std::string(error.what())); }
        }
        CTEST_CHECK_MESSAGE(failures.empty(),(ii::core::join_fields(failures, '\n')).c_str()); CTEST_COMPARE(won, 1);
        const auto owner = store->execute("shared", "TaskGet", {{"taskId", "1"}}).data["task"].object()["owner"].text();
        const auto busy = store->execute("shared", "TaskClaim", {{"taskId", "2"}, {"owner", owner}, {"checkOwnerBusy", true}}).data;
        CTEST_COMPARE(busy["reason"], "owner_busy"); CTEST_CHECK(!busy["success"].flag());
    }
    void unicodeOwnerSurvivesPersistentReload() {
        agent_ctest::Workspace root; a::TaskStore store(root.join("tasks")); create(store, "a");
        const auto owner = agent_ctest::repeat(std::string("\xf0\x9f\x9b\xa0"),128);
        store.execute("a", "TaskClaim", {{"taskId", "1"}, {"owner", owner}});
        a::TaskStore reopened(root.join("tasks"));
        CTEST_COMPARE(reopened.execute("a", "TaskGet", {{"taskId", "1"}}).data["task"].object()["owner"].text(), owner);
        const auto before = reopened.snapshot("a");
        fails([&] { reopened.execute("a", "TaskUpdate", {{"taskId", "1"}, {"owner", owner + "x"}}); });
        CTEST_COMPARE(reopened.snapshot("a"), before);
    }
    void todosIsolationAndCorruptStorage() {
        agent_ctest::Workspace root; a::TaskStore store(root.join("tasks"));
        const ii::json::Array todos{ii::json::Object{{"content", "Verify build"}, {"activeForm", "Verifying build"}, {"status", "in_progress"}}};
        CTEST_COMPARE(store.execute("a", "TodoWrite", {{"todos", todos}}).data["newTodos"].array(), todos);
        CTEST_COMPARE(store.execute("a", "TodoRead", {}).data["todos"].array(), todos);
        CTEST_CHECK(store.execute("b", "TodoRead", {}).data["todos"].array().empty());
        auto done = todos[0].object(); done["status"] = "completed";
        store.execute("a", "TodoWrite", {{"todos", ii::json::Array{done}}});
        CTEST_COMPARE(store.execute("a", "TodoRead", {}).data["todos"].array(), ii::json::Array{done});
        // Completed evidence remains visible until an explicit empty replacement.
        fails([&] { store.execute("a", "TodoWrite", {{"todos", ii::json::Array{ii::json::Object{{"content", ""}}}}}); });
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(root.join("tasks/a/board.json")); CTEST_CHECK(agent_files::openWrite(file,filePathForIO));
        agent_files::write(file,"{broken"); file.close();
        fails([&] { create(store, "a"); }, ErrorCode::ProtocolError);
        CTEST_CHECK(agent_files::openRead(file,filePathForIO)); CTEST_COMPARE(agent_files::read(file,file.size()), std::string("{broken"));
    }
    void processesCoordinateAndWaitingCanBeCancelled() {
        agent_ctest::Workspace root; a::TaskStore store(root.join("tasks"));
        std::vector<agent_ctest::Process> children;
        for (int n = 0; n < 8; ++n) {
            children.push_back(agent_ctest::launch(agent_ctest::executable(), {"--task-worker", root.join("tasks"), "shared", "create", std::to_string(n)},{},nullptr));
        }
        for (auto& child : children) {
            const auto reply=agent_ctest::collect(child,15000);
            CTEST_CHECK_MESSAGE(reply.code==0,reply.diagnostic.c_str());
            const auto& output=reply.output;
            const auto document=ii::json::read_document(output).value_or(ii::json::Item{});
            CTEST_CHECK_MESSAGE(document.is_object(),output.data());
            CTEST_CHECK(document.object()["task"].is_object());
        }
        CTEST_COMPARE(store.snapshot("shared")["tasks"].array().size(), 8);
        for (int n = 0; n < 8; ++n)
            children[n]=agent_ctest::launch(agent_ctest::executable(), {"--task-worker", root.join("tasks"), "shared", "claim", std::to_string(n)},{},nullptr);
        int wins = 0;
        for (auto& child : children) {
            const auto reply=agent_ctest::collect(child,15000);
            CTEST_CHECK_MESSAGE(reply.code==0,reply.diagnostic.c_str());
            const auto& output=reply.output;
            const auto document=ii::json::read_document(output).value_or(ii::json::Item{});
            CTEST_CHECK_MESSAGE(document.is_object(),output.data());
            CTEST_CHECK(document.object()["success"].is_boolean());
            if (document.object()["success"].flag()) ++wins;
        }
        CTEST_COMPARE(wins, 1);
        iiFileProvider::native::FileLease lock(root.join("tasks/shared/board.lock")); CTEST_CHECK(lock.acquire());
        CancellationToken token;
        auto waiting = std::async(std::launch::async, [&] {
            try { store.snapshot("shared", token); return ErrorCode::None; } catch (const Error& e) { return e.code(); }
        });
        std::this_thread::sleep_for(50ms); token.cancel();
        CTEST_CHECK(waiting.wait_for(1s) == std::future_status::ready); CTEST_COMPARE(waiting.get(), ErrorCode::Cancelled);
        lock.release();
#if defined(__unix__) || defined(__APPLE__)
        CTEST_CHECK(agent_ctest::rename(root.join("tasks/shared/board.json"), root.join("saved.json")));
        CTEST_CHECK(createNativeTestLink(root.join("saved.json"), root.join("tasks/shared/board.json")));
        fails([&] { store.snapshot("shared"); }, ErrorCode::StorageFailure);
#endif
    }
    void modelToolsResumeContextPolicyAndFork() {
        agent_ctest::Workspace root; a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        options.taskToolsEnabled = true; options.projectContext.enabled = false; options.compaction.automatic = false;
        int createdHooks = 0; bool rejectCompletion = false;
        options.hooks.push_back([&](const a::HookInput& input, const CancellationToken&) {
            if (input.kind == a::HookKind::TaskCreated) ++createdHooks;
            return a::HookResult{input.kind == a::HookKind::TaskCompleted && rejectCompletion, {}};
        });
        auto model = std::make_shared<Model>(); auto registry = std::make_shared<a::ToolRegistry>();
        model->replies = {{{}, {{"find", "ToolSearch", {{"query", "select:TaskCreate"}}}}},
            {{}, {{"create", "TaskCreate", {{"subject", "Verify"}, {"description", "Run tests"}}}}}, {"done", {}}};
        std::string id;
        {
            a::Engine engine(model, registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Plan), options);
            id = engine.createSession("fixture", root.path()).id;
            CTEST_COMPARE(engine.run({id, "Create a verification task"}).result.get().status, a::RunStatus::Completed);
            CTEST_COMPARE(engine.runTaskTool(id, "TaskList").data["tasks"].array().size(), 1);
            CTEST_COMPARE(createdHooks, 1); rejectCompletion = true;
            CTEST_CHECK(engine.runTaskTool(id, "TaskUpdate", {{"taskId", "1"}, {"status", "completed"}}).isError);
            CTEST_COMPARE(engine.runTaskTool(id, "TaskGet", {{"taskId", "1"}}).data["task"].object()["status"], "pending");
            CTEST_COMPARE(model->requests.size(), 3);
            CTEST_CHECK(std::any_of(model->requests[2].messages.begin(), model->requests[2].messages.end(),
                [](const auto& m) { return m.metadata.contains("iilocal.task_state"); }));
            const auto fork = engine.forkSession(id); CTEST_CHECK(engine.runTaskTool(fork.id, "TaskList").data["tasks"].array().empty());
            CTEST_COMPARE(engine.run({fork.id, "Continue with this conversation's task list"}).result.get().status, a::RunStatus::Completed);
            const auto& messages = model->requests.back().messages;
            CTEST_CHECK(std::any_of(messages.begin(), messages.end(), [](const auto& m) {
                return m.metadata.contains("iilocal.task_state") && m.text.contains("\"taskCount\":0");
            })); // A fork must not mistake copied parent tool results for its live task state.
        }
        a::Engine resumed(model, registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Default,
            std::vector<a::PermissionRule>{{"TaskUpdate", a::PermissionBehavior::Deny}}), options);
        CTEST_CHECK(resumed.runTaskTool(id, "TaskUpdate", {{"taskId", "1"}, {"status", "completed"}}).isError);
        CTEST_COMPARE(resumed.runTaskTool(id, "TaskGet", {{"taskId", "1"}}).data["task"].object()["status"], "pending");
        fails([&] { resumed.runTaskTool("00000000-0000-0000-0000-000000000000", "TaskList"); }, ErrorCode::NotFound);
    }
};
int main(int argc, char** argv) {
     const auto args = std::vector<std::string>(argv,argv+argc);
    if (args.size() == 6 && args[1] == "--task-worker") {
        try {
            a::TaskStore store(args[2]);
            auto value = args[4] == "create" ? create(store, args[3], args[5])
                : store.execute(args[3], "TaskClaim", {{"taskId", "1"}, {"owner", args[5]}}).data;
            std::cout << ii::json::serialize(value).data() << std::endl;
            if (!std::cout) { std::cerr << "Cannot flush task worker response" << std::endl; return 2; }
            return 0;
        } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    }
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    TaskTests tests;
#ifdef _WIN32
    runner.run("nativeLockSharingWaitsWithoutLosingTaskState", [&] { tests.nativeLockSharingWaitsWithoutLosingTaskState(); });
    runner.run("nativeLockSharingCanBeCancelled", [&] { tests.nativeLockSharingCanBeCancelled(); });
    runner.run("atomicTaskPublicationWaitsForAReader", [&] { tests.atomicTaskPublicationWaitsForAReader(); });
    runner.run("persistentTaskSharingFailurePreservesTheOriginalBoard", [&] { tests.persistentTaskSharingFailurePreservesTheOriginalBoard(); });
    runner.run("taskPublicationCanBeCancelledWithoutChangingTheBoard", [&] { tests.taskPublicationCanBeCancelledWithoutChangingTheBoard(); });
#endif
    runner.run("retiredNamespaceCannotBeRecreatedByStaleOwners", [&] { tests.retiredNamespaceCannotBeRecreatedByStaleOwners(); });
    runner.run("verificationCanReadTheBoardBeforePublication", [&] { tests.verificationCanReadTheBoardBeforePublication(); });
    runner.run("verificationSideEffectsCannotBeOverwrittenByAStaleCommit", [&] { tests.verificationSideEffectsCannotBeOverwrittenByAStaleCommit(); });
    runner.run("persistentLifecycleAndDependencies", [&] { tests.persistentLifecycleAndDependencies(); });
    runner.run("validationTransactionsAndHooks", [&] { tests.validationTransactionsAndHooks(); });
    runner.run("concurrentCreationAndAtomicClaim", [&] { tests.concurrentCreationAndAtomicClaim(); });
    runner.run("unicodeOwnerSurvivesPersistentReload", [&] { tests.unicodeOwnerSurvivesPersistentReload(); });
    runner.run("todosIsolationAndCorruptStorage", [&] { tests.todosIsolationAndCorruptStorage(); });
    runner.run("processesCoordinateAndWaitingCanBeCancelled", [&] { tests.processesCoordinateAndWaitingCanBeCancelled(); });
    runner.run("modelToolsResumeContextPolicyAndFork", [&] { tests.modelToolsResumeContextPolicyAndFork(); });
    return runner.result();
}
