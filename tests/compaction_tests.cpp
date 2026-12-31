#include <algorithm>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <cstdint>
#include <limits>
#include <AgentText.h>
#include <AgentFiles.h>
#include <RequestId.h>
#include "iiMultimodalAgent/agent/Engine.h"
#include "CTestSupport.h"
#include "EventWait.h"
#include <atomic>
#include <chrono>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
namespace {
std::string uuid() { return iiLocalLLM::detail::requestId(); }
void populate(a::SessionLease& lease) {
    lease.append({"u1", a::MessageRole::User, "Preserve the release requirements"});
    lease.append({"a1", a::MessageRole::Assistant, {}, {{"call1", "Read", {{"path", "a.txt"}}}}});
    lease.append({"t1", a::MessageRole::Tool, std::string(3000, 'x'), {}, "call1", false, {{"actual", true}}});
    lease.append({"a2", a::MessageRole::Assistant, "Observed the requirements"});
    lease.append({"u2", a::MessageRole::User, "Now implement them exactly"});
}
a::Compaction checkpoint(const a::Session& s, bool summary = false) {
    a::Compaction c; c.id = uuid(); c.atMessageId = s.messages.back().id;
    if (!s.compactions.empty()) c.previousId = s.compactions.back().id;
    if (summary) { c.throughMessageId = "t1"; c.summary = "Release requirements were read in a.txt (t1)."; }
    else c.clearedToolMessageIds = {"t1"};
    c.inputTokensBefore = 4000; c.inputTokensAfter = 400;
    return c;
}
}
class BudgetModel : public a::Model {
public:
    int window = 4096;
    bool waitOnSummary = false, invalidSummary = false, recall = false, oversizedSummary = false;
    std::atomic_bool summaryStarted = false;
    std::vector<a::ModelRequest> requests;
    std::optional<ContextBudget> measure(const a::ModelRequest& request, const CancellationToken& token) override {
        token.throwIfCancelled(); std::int64_t count = 100 + request.systemPrompt.size() + request.tools.size() * 40;
        for (const auto& m : request.messages) count += m.text.size() + 10;
        return ContextBudget{count, window};
    }
    a::ModelReply generate(const a::ModelRequest& request, const CancellationToken& token, const TextCallback&) override {
        const auto count = measure(request, token).value();
        if (count.inputTokens + request.generation.maxTokens > count.contextTokens) throw Error(ErrorCode::ContextOverflow, "uncompacted input");
        requests.push_back(request);
        if (request.summarizing) {
            summaryStarted = true;
            while (waitOnSummary) { token.throwIfCancelled(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
            if (oversizedSummary) return {std::string(window, 'z'), {}, {100, window, 0, 0}};
            if (invalidSummary) return {{}, {{"unexpected", "Write", {}}}};
            return {"Preserve the release requirements, observed results and unfinished work. Source: u1.", {}, {int(count.inputTokens), 20, 0, 0}};
        }
        if (recall && request.messages.back().role != a::MessageRole::Tool)
            return {{}, {{"recall1", "iiLocalLLM.session.read", {{"message_id", "t1"}, {"offset", 200}, {"limit", 128}}}}};
        return {"continued", {}};
    }
};
class CatalogBudgetModel final : public a::Model {
public:
    int turn=0;
    std::optional<ContextBudget> measure(const a::ModelRequest& request,const CancellationToken&)override {
        std::int64_t tokens=100;for(const auto& tool:request.tools)tokens+=tool.description.size();
        for(const auto& message:request.messages)tokens+=message.text.size();
        return ContextBudget{tokens,4096};
    }
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken& token,const TextCallback&)override {
        if(measure(request,token)->inputTokens+request.generation.maxTokens>4096)
            throw Error(ErrorCode::ContextOverflow,"Catalog did not fit");
        ++turn;
        if(turn==1)return {{},{{"search","ToolSearch",{{"query","select:Inspect"}}}}};
        if(turn==2)return {{},{{"inspect","Inspect",{}}}};
        return {"observed",{}, {100,1,0,0}};
    }
};
class CompactionTests {
public:
    void oversizedEagerCatalogUsesDiscoveryWithoutChangingTheNativeWindow() {
        agent_ctest::Workspace root;a::EngineOptions options{.decision={.enabled=false}};
        options.sessionsDirectory=root.join("sessions");options.projectContext.enabled=false;options.taskToolsEnabled=false;
        auto registry=std::make_shared<a::ToolRegistry>();
        for(const auto& name:{"Inspect","Other","Third"}) {
            a::Tool tool;tool.definition={name,std::string(1700,'d'),{{"type","object"}}};
            tool.execute=[](const ii::json::Object&,const a::ToolContext&){return a::ToolResult{"observation"};};registry->add(std::move(tool));
        }
        auto model=std::make_shared<CatalogBudgetModel>();
        a::Engine engine(model,registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),options);
        auto session=engine.createSession("model://test",root.path());a::RunRequest request{session.id,"Inspect the workspace"};request.generation.maxTokens=64;
        const auto result=engine.run(request).result.get();CTEST_CHECK_MESSAGE(result.status==a::RunStatus::Completed,(result.errorMessage).c_str());
        CTEST_COMPARE(model->turn,3);CTEST_COMPARE(result.usage.compactions,0);CTEST_COMPARE(registry->definitions().size(),3);
        for(const auto& definition:registry->definitions())CTEST_CHECK(!definition.deferred);
    }
    void newRequestMayUseTheWindowAboveTheProactiveWatermark() {
        agent_ctest::Workspace root;a::EngineOptions options{.decision={.enabled=false}};
        options.sessionsDirectory=root.join("sessions");options.projectContext.enabled=false;options.taskToolsEnabled=false;
        auto model=std::make_shared<BudgetModel>();model->window=4096;
        a::Engine engine(model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(),options);
        const auto session=engine.createSession("model://fixture",root.path()).id;
        a::RunRequest request{session,std::string(3500,'x')};request.generation.maxTokens=64;
        const auto result=engine.run(request).result.get();
        CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_COMPARE(result.usage.compactions,0);
        CTEST_CHECK(model->requests.size()==1);const auto budget=model->measure(model->requests.front(),{}).value();
        CTEST_CHECK(budget.inputTokens>std::int64_t((budget.contextTokens-64)*options.compaction.triggerFraction));
        CTEST_CHECK(budget.inputTokens+64<=budget.contextTokens);
        const auto other=engine.createSession("model://fixture",root.path()).id;
        a::RunRequest overflow{other,std::string(4200,'x')};overflow.generation.maxTokens=64;
        CTEST_COMPARE(engine.run(overflow).result.get().status,a::RunStatus::Failed);
    }
    void automaticMicroCompactionAndRecall() {
        agent_ctest::Workspace root; a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        auto model = std::make_shared<BudgetModel>(); model->window = 2048; model->recall = true;
        a::Engine engine(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), options);
        auto session = engine.createSession("model://test", root.path());
        { a::SessionStore store(options.sessionsDirectory); auto lease = store.acquire(session.id); populate(*lease); }
        std::vector<a::EventKind> events;
        const auto result = engine.run({session.id, "continue"}, [&](const a::Event& e) { events.push_back(e.kind); }).result.get();
        CTEST_CHECK_MESSAGE(result.status == a::RunStatus::Completed, (result.errorMessage).c_str());
        CTEST_COMPARE(result.usage.compactions, 1); CTEST_COMPARE(result.usage.summaryGeneratedTokens, 0);
        CTEST_CHECK(std::ranges::contains(events, a::EventKind::Compacted));
        session = engine.session(session.id); CTEST_COMPARE(session.messages[2].text.size(), 3000);
        CTEST_COMPARE(session.compactions.size(), 1); CTEST_CHECK(session.compactions.front().summary.empty());
        CTEST_CHECK(model->requests.back().messages.back().text.contains(std::string(100, 'x')));
        CTEST_CHECK(a::pendingToolCalls(a::modelMessages(session)).empty());
    }
    void rollingSummaryAndExactLatestInput() {
        agent_ctest::Workspace root; a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        auto model = std::make_shared<BudgetModel>();
        a::Engine engine(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), options);
        auto session = engine.createSession("model://test", root.path());
        { a::SessionStore store(options.sessionsDirectory); auto lease = store.acquire(session.id);
          lease->append({"u1", a::MessageRole::User, "Exact current requirement"});
          for (int i = 0; i < 6; ++i) lease->append({"a" + std::to_string(i), a::MessageRole::Assistant, std::string(1200, char(char('a' + i)))}); }
        const auto original = engine.session(session.id).messages;
        const auto result = engine.compact({session.id}).result.get();
        CTEST_CHECK_MESSAGE(result.status == a::RunStatus::Completed, (result.errorMessage).c_str());
        CTEST_COMPARE(result.turns, 0); CTEST_COMPARE(result.usage.compactions, 1);
        CTEST_CHECK(result.usage.summaryGeneratedTokens >= 40); // Multiple bounded chunks, not silent head truncation.
        session = engine.session(session.id); CTEST_COMPARE(session.messages, original);
        const auto visible = a::modelMessages(session); CTEST_COMPARE(visible[1].text, "Exact current requirement");
        CTEST_CHECK(visible.size() < original.size()); CTEST_COMPARE(session.compactions.back().retainedUserMessageId, "u1");
        for (const auto& r : model->requests) {
            CTEST_CHECK(r.summarizing); CTEST_CHECK(r.tools.empty());
            CTEST_CHECK(r.messages.back().text.contains("Exact current requirement"));
        }
        const auto summaryCalls = model->requests.size();
        const auto repeated = engine.compact({session.id}).result.get();
        CTEST_COMPARE(repeated.errorCode, ErrorCode::ContextOverflow);
        CTEST_COMPARE(model->requests.size(), summaryCalls); // No raw prefix progress: do not spend another summary call.
        CTEST_COMPARE(engine.session(session.id).compactions.size(), 1);
        const auto continued = engine.run({session.id, "Resume from the summary"}).result.get();
        CTEST_COMPARE(continued.status, a::RunStatus::Completed); CTEST_COMPARE(model->requests.back().messages.back().text, "Resume from the summary");
    }
    void summaryCancellationAndInvalidOutputDoNotCommit() {
        agent_ctest::Workspace root; a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        auto model = std::make_shared<BudgetModel>(); model->waitOnSummary = true;
        a::Engine engine(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), options);
        const auto session = engine.createSession("model://test", root.path());
        { a::SessionStore store(options.sessionsDirectory); auto lease = store.acquire(session.id); populate(*lease); }
        auto handle = engine.compact({session.id});
        CTEST_WAIT_VERIFY(model->summaryStarted.load(), 3000);
        CTEST_COMPARE(engine.compact({session.id}).result.get().errorCode, ErrorCode::ModelInUse);
        handle.cancel(); CTEST_COMPARE(handle.result.get().status, a::RunStatus::Cancelled);
        CTEST_CHECK(engine.session(session.id).compactions.empty()); CTEST_COMPARE(engine.session(session.id).messages.size(), 5);
        model->waitOnSummary = false; model->invalidSummary = true;
        CTEST_COMPARE(engine.compact({session.id}).result.get().errorCode, ErrorCode::ProtocolError);
        CTEST_CHECK(engine.session(session.id).compactions.empty());
    }
    void compactedReadsCannotAuthorizeEdits() {
        agent_ctest::Workspace root; auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, root.path());
        a::ToolRunner runner(registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        a::ToolContext context; context.sessionId = "read-session"; context.workingDirectory = root.path(); context.artifactsDirectory = root.join("artifacts");
        CTEST_CHECK(!runner.run({"w", "Write", {{"path", "file.txt"}, {"content", "before"}}}, context).isError);
        CTEST_CHECK(!runner.run({"r", "Read", {{"path", "file.txt"}}}, context).isError);
        context.contextRevision = 1;
        CTEST_CHECK(runner.run({"w2", "Write", {{"path", "file.txt"}, {"content", "after"}}}, context).isError);
        CTEST_CHECK(!runner.run({"r2", "Read", {{"path", "file.txt"}}}, context).isError);
        CTEST_CHECK(!runner.run({"w3", "Write", {{"path", "file.txt"}, {"content", "after"}}}, context).isError);
    }
    void automaticSummaryPreservesCurrentPrompt() {
        agent_ctest::Workspace root; a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        auto model = std::make_shared<BudgetModel>();
        a::Engine engine(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), options);
        const auto session = engine.createSession("model://test", root.path());
        { a::SessionStore store(options.sessionsDirectory); auto lease = store.acquire(session.id);
          lease->append({"u1", a::MessageRole::User, "Earlier requirement"});
          for (int i = 0; i < 6; ++i) lease->append({"a" + std::to_string(i), a::MessageRole::Assistant, std::string(1200, 'x')}); }
        const auto result = engine.run({session.id, "Exact current requirement"}).result.get();
        CTEST_CHECK_MESSAGE(result.status == a::RunStatus::Completed, (result.errorMessage).c_str());
        CTEST_COMPARE(result.usage.compactions, 1); CTEST_CHECK(result.usage.summaryGeneratedTokens > 0);
        CTEST_COMPARE(model->requests.back().messages.back().text, "Exact current requirement");
        CTEST_COMPARE(engine.session(session.id).messages.size(), 9);
    }
    void boundedFailuresHooksAndDisabledAutomatic() {
        agent_ctest::Workspace root; a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        bool reject = true; int beforeHooks = 0, afterHooks = 0;
        options.hooks.push_back([&](const a::HookInput& input, const CancellationToken&) {
            a::HookResult result;
            if (input.kind == a::HookKind::BeforeCompact) { ++beforeHooks; result.feedback = "Keep exact source identifiers"; }
            if (input.kind == a::HookKind::AfterCompact) { ++afterHooks; result.block = reject; }
            return result;
        });
        auto model = std::make_shared<BudgetModel>();
        a::Engine engine(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), options);
        const auto session = engine.createSession("model://test", root.path());
        { a::SessionStore store(options.sessionsDirectory); auto lease = store.acquire(session.id); populate(*lease); }
        CTEST_COMPARE(engine.compact({session.id}).result.get().errorCode, ErrorCode::InvalidArgument);
        CTEST_COMPARE(beforeHooks, 1); CTEST_COMPARE(afterHooks, 1); CTEST_CHECK(engine.session(session.id).compactions.empty());
        reject = false; model->oversizedSummary = true;
        CTEST_COMPARE(engine.compact({session.id}).result.get().errorCode, ErrorCode::ContextOverflow);
        CTEST_CHECK(engine.session(session.id).compactions.empty());
        model->oversizedSummary = false;
        auto config = options; config.compaction.automatic = false;
        a::Engine disabled(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), config);
        model->window = 2048;
        CTEST_COMPARE(disabled.run({session.id, "continue"}).result.get().errorCode, ErrorCode::ContextOverflow);
        CTEST_CHECK(engine.session(session.id).compactions.empty());
        config.compaction.triggerFraction = std::numeric_limits<double>::quiet_NaN();
        CTEST_THROWS(Error, a::Engine(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), config));
    }
    void oldAdaptersAndOversizedCurrentInputFailExplicitly() {
        class Unmeasured : public a::Model {
        public: a::ModelReply generate(const a::ModelRequest&, const CancellationToken&, const TextCallback&) override { return {"answer", {}}; }
        };
        agent_ctest::Workspace root; a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        a::Engine engine(std::make_shared<Unmeasured>(), std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), options);
        const auto session = engine.createSession("model://test", root.path());
        CTEST_COMPARE(engine.run({session.id, "hello"}).result.get().status, a::RunStatus::Completed);
        CTEST_COMPARE(engine.compact({session.id}).result.get().errorCode, ErrorCode::RuntimeUnavailable);
        auto model = std::make_shared<BudgetModel>();
        a::Engine measured(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), options);
        CTEST_COMPARE(measured.run({session.id, std::string(5000, 'x')}).result.get().errorCode, ErrorCode::ContextOverflow);
        const auto restored = engine.session(session.id);
        CTEST_COMPARE(restored.messages.back().text.size(), 5000); CTEST_CHECK(restored.compactions.empty());
    }
    void durableViewRetainsOriginalAndToolPairs() {
        agent_ctest::Workspace root; a::SessionStore store(root.path()); auto s = store.create("model://test", {}, root.path());
        {
            auto lease = store.acquire(s.id); populate(*lease); const auto original = lease->session().messages;
            lease->compact(checkpoint(lease->session()));
            CTEST_COMPARE(lease->session().messages, original);
            const auto visible = a::modelMessages(lease->session());
            CTEST_COMPARE(visible.size(), original.size()); CTEST_COMPARE(visible[2].toolCallId, "call1");
            CTEST_CHECK(visible[2].text.contains("t1")); CTEST_CHECK(visible[2].text.size() < 500);
            CTEST_CHECK(visible[2].data.empty()); CTEST_CHECK(a::pendingToolCalls(visible).empty());
        }
        s = store.load(s.id); CTEST_COMPARE(s.compactions.size(), 1); CTEST_COMPARE(s.messages[2].text.size(), 3000);
        const auto copy = store.fork(s.id); CTEST_COMPARE(a::modelMessages(copy), a::modelMessages(s));
        const auto earlier = store.fork(s.id, "a2"); CTEST_CHECK(earlier.compactions.empty());
        CTEST_THROWS(Error, store.fork(s.id, "a1"));
    }
    void summaryBoundaryAndCheckpointValidation() {
        agent_ctest::Workspace root; a::SessionStore store(root.path()); auto s = store.create("model://test", {}, root.path());
        auto lease = store.acquire(s.id); populate(*lease);
        auto c = checkpoint(lease->session(), true); c.throughMessageId = "a1";
        CTEST_THROWS(Error, lease->compact(c)); // Cannot split call1 from its result.
        c.throughMessageId = "t1"; c.atMessageId = "unknown";
        CTEST_THROWS(Error, lease->compact(c));
        c.atMessageId = "u2"; lease->compact(c);
        const auto visible = a::modelMessages(lease->session());
        CTEST_COMPARE(visible.size(), 3); CTEST_CHECK(visible.front().text.contains(c.summary));
        CTEST_COMPARE(visible.back().text, "Now implement them exactly");
        CTEST_CHECK(a::pendingToolCalls(visible).empty());
        CTEST_THROWS(Error, lease->compact(c)); // Duplicate / stale previous checkpoint.
        auto bad = checkpoint(lease->session()); bad.clearedToolMessageIds = {"u2"};
        CTEST_THROWS(Error, lease->compact(bad));
    }
    void versionOneMigrationAndTornCheckpoint() {
        std::string stage = "create";
        try {
            agent_ctest::Workspace root;
            a::SessionStore store(root.path());
            auto s = store.create("model://test", {}, root.path());
            std::vector<a::Message> originalMessages;
            {
                auto lease = store.acquire(s.id); populate(*lease);
                originalMessages = lease->session().messages;
            }
            iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(root.join(s.id + "/transcript.jsonl")); CTEST_CHECK(agent_files::openRead(file,filePathForIO));
            auto bytes = agent_files::read(file,file.size()); file.close(); agent_text::substitute(bytes,"\"version\":2", "\"version\":1");
            CTEST_CHECK(agent_files::openWrite(file,filePathForIO)); CTEST_COMPARE(agent_files::write(file,bytes), bytes.size()); file.close();
            stage = "migrate and compact";
            { auto lease = store.acquire(s.id); lease->compact(checkpoint(lease->session(), true)); }
            CTEST_CHECK(agent_files::openRead(file,filePathForIO)); CTEST_CHECK(agent_files::line(file,1048576).contains("\"version\":2")); file.close();
            CTEST_CHECK(agent_ctest::openAppend(file,filePathForIO)); agent_files::write(file,"{\"type\":\"compaction\""); file.close();
            stage = "recover torn checkpoint";
            s = store.load(s.id); CTEST_COMPARE(s.compactions.size(), 1); CTEST_COMPARE(s.messages, originalMessages);
            CTEST_COMPARE(store.load(s.id).messages, originalMessages);
            CTEST_CHECK(agent_ctest::openAppend(file,filePathForIO)); agent_files::write(file,"{\"type\":\"compaction\",\"checkpoint\":{}}\n"); file.close();
            CTEST_THROWS(Error, store.load(s.id)); // Complete corrupt records are never silently discarded.
        } catch (const std::exception& error) {
            agent_ctest::fail(__FILE__, __LINE__, (stage + ": " + std::string(error.what())).c_str());
        }
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    CompactionTests tests;
    runner.run("oversizedEagerCatalogUsesDiscoveryWithoutChangingTheNativeWindow", [&] { tests.oversizedEagerCatalogUsesDiscoveryWithoutChangingTheNativeWindow(); });
    runner.run("newRequestMayUseTheWindowAboveTheProactiveWatermark", [&] { tests.newRequestMayUseTheWindowAboveTheProactiveWatermark(); });
    runner.run("automaticMicroCompactionAndRecall", [&] { tests.automaticMicroCompactionAndRecall(); });
    runner.run("rollingSummaryAndExactLatestInput", [&] { tests.rollingSummaryAndExactLatestInput(); });
    runner.run("summaryCancellationAndInvalidOutputDoNotCommit", [&] { tests.summaryCancellationAndInvalidOutputDoNotCommit(); });
    runner.run("compactedReadsCannotAuthorizeEdits", [&] { tests.compactedReadsCannotAuthorizeEdits(); });
    runner.run("automaticSummaryPreservesCurrentPrompt", [&] { tests.automaticSummaryPreservesCurrentPrompt(); });
    runner.run("boundedFailuresHooksAndDisabledAutomatic", [&] { tests.boundedFailuresHooksAndDisabledAutomatic(); });
    runner.run("oldAdaptersAndOversizedCurrentInputFailExplicitly", [&] { tests.oldAdaptersAndOversizedCurrentInputFailExplicitly(); });
    runner.run("durableViewRetainsOriginalAndToolPairs", [&] { tests.durableViewRetainsOriginalAndToolPairs(); });
    runner.run("summaryBoundaryAndCheckpointValidation", [&] { tests.summaryBoundaryAndCheckpointValidation(); });
    runner.run("versionOneMigrationAndTornCheckpoint", [&] { tests.versionOneMigrationAndTornCheckpoint(); });
    return runner.result();
}
