#include "NativeFixture.h"
#include <iiSDKCore/Runtime/Callbacks.h>
#include <iiJson/Document.h>
#include <string>
#include <chrono>
#include <memory>
#include <iiMultimodalAgent/agent/QuestionInbox.h>
#include <iiMultimodalAgent/agent/NativeQuestionBridge.h>
#include <iiMultimodalAgent/agent/UserQuestions.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include "SignalRecorder.h"
#include <future>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
ii::json::Object question() {return {{"questions",ii::json::Array{ii::json::Object{{"question","Which renderer?"},{"header","Renderer"},
    {"options",ii::json::Array{ii::json::Object{{"label","Desktop"},{"description","Native"}},ii::json::Object{{"label","Web"},{"description","Browser"}}}}}}}};}
struct Fixture {
    agent_ctest::Workspace root;std::shared_ptr<a::ToolRegistry> registry=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::RulePolicy> policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    Fixture(){registry->add(a::userQuestionTool({false,"markdown"}));}
    std::future<a::ToolResult> run(a::Hook hook,std::string id="owner",CancellationToken token={}) {
        return std::async(std::launch::async,[=,this] {
            a::ToolRunnerOptions options;options.hooks={hook};
            return a::ToolRunner(registry,policy,options).run({id,"AskUserQuestion",question()},{id,"run",root.path(),{},token});
        });
    }
};
std::string id(a::QuestionInbox& box){return box.requests().front().object()["request_id"].text();}
}
class QuestionInboxTests {
    ii::runtime::EventLoop events{2048};
public:
    void nativeViewModelReceivesDeltasAndSendsValidatedReplies() {
        Fixture f; a::QuestionInbox box(events);
        auto model=std::make_shared<a::presentation::NativeQuestionViewModel>();
        a::presentation::NativeQuestionBridge bridge(&box,model);
        auto first=f.run(box.hook(),"native-first");
        INBOX_WAIT_COMPARE(model->rows.get().size(),std::size_t(1));
        auto row=model->rows.get().front();
        row->editOther("Direct answer");
        auto second=f.run(box.hook(),"native-second");
        INBOX_WAIT_DEFAULT(model->hasWaiting.get());
        CTEST_COMPARE(model->rows.get().front(),row);
        CTEST_COMPARE(row->other.get(),std::string("Direct answer"));
        model->submit();
        INBOX_WAIT_COMPARE(box.requests().size(),1);
        CTEST_COMPARE(first.get().data["answers"].object()["Which renderer?"],"Direct answer");
        INBOX_WAIT_COMPARE(model->rows.get().size(),std::size_t(1));
        CTEST_CHECK(!row->active());
        model->rows.get().front()->options.front()->toggled(true);
        model->submit();
        INBOX_WAIT_DEFAULT(box.requests().empty());
        CTEST_COMPARE(second.get().data["answers"].object()["Which renderer?"],"Desktop");
        CTEST_CHECK(!model->open.get());
    }
    void nativeViewModelRecoversAMissedRequestEvent() {
        Fixture f; a::QuestionInbox box(events);
        auto model=std::make_shared<a::presentation::NativeQuestionViewModel>();
        a::presentation::NativeQuestionBridge bridge(&box,model);
        auto first=f.run(box.hook(),"recovery-first");
        INBOX_WAIT_COMPARE(model->rows.get().size(),std::size_t(1));
        const auto firstId=box.requests().front().object()["request_id"].text();
        CTEST_CHECK(model->change.send({firstId,std::nullopt,0})); // Simulate a missed notification.
        auto second=f.run(box.hook(),"recovery-second");
        INBOX_WAIT_DEFAULT(model->hasWaiting.get());
        CTEST_COMPARE(model->read.send({})->requests.size(),std::size_t(2));
        model->skip(); INBOX_WAIT_COMPARE(box.requests().size(),1);
        model->decline(); INBOX_WAIT_DEFAULT(box.requests().empty());
        CTEST_CHECK(!first.get().isError); CTEST_CHECK(second.get().isError);
    }
    void retiredNativeBridgeCannotSubmit() {
        Fixture f; a::QuestionInbox box(events);
        auto model=std::make_shared<a::presentation::NativeQuestionViewModel>();
        auto bridge=std::make_unique<a::presentation::NativeQuestionBridge>(&box,model);
        auto pending=f.run(box.hook(),"retired");
        INBOX_WAIT_COMPARE(model->rows.get().size(),std::size_t(1));
        bridge.reset();
        model->submit(); CTEST_COMPARE(box.requests().size(),1);
        CTEST_CHECK(box.reject(id(box))); CTEST_CHECK(pending.get().isError);
    }
    void changedRequestCanBeQueriedWithoutReadingTheWholeQueue() {
        Fixture f; a::QuestionInbox box(events);
        agent_ctest::SignalRecorder deltas(events,box.requestDelta);
        agent_ctest::SignalRecorder reconciled(events,box.requestsReconciled);
        auto first=f.run(box.hook(),"first");
        INBOX_WAIT_COMPARE(deltas.size(),1);
        const auto firstId=std::get<0>(deltas.back());
        const auto selected=box.requestSnapshot(firstId);
        CTEST_COMPARE(selected.position,0);
        CTEST_COMPARE(selected.request["request_id"].text(),firstId);
        auto second=f.run(box.hook(),"second");
        INBOX_WAIT_COMPARE(deltas.size(),2);
        const auto secondId=std::get<0>(deltas.back());
        CTEST_COMPARE(box.requestSnapshot(secondId).position,1);
        CTEST_CHECK(box.submit(firstId,{}));
        INBOX_WAIT_COMPARE(deltas.size(),3);
        CTEST_COMPARE(box.requestSnapshot(firstId).position,-1);
        CTEST_COMPARE(box.requestSnapshot(secondId).position,0);
        box.refresh();
        CTEST_COMPARE(reconciled.size(),1); // Explicit recovery is reported without a fake change.
        CTEST_CHECK(box.reject(secondId));
        CTEST_CHECK(!first.get().isError); CTEST_CHECK(second.get().isError);
    }
    void idleInboxDoesNotPoll() {
        a::QuestionInbox box(events);
        CTEST_CHECK(!events.failure_count());
        agent_ctest::SignalRecorder changed(events,box.requestsChanged);
        agent_ctest::processFor(150);
        CTEST_COMPARE(changed.size(),0);
    }
    void mcpQuestionWaitDoesNotLockAppMutations() {
        Fixture f;a::QuestionInbox box(events);
        a::Tool mutation;mutation.definition={"navigate","Mutate app state",{{"type","object"}},{},false,false};
        mutation.execute=[](const auto&,const auto&){return a::ToolResult{"navigation completed"};};f.registry->add(mutation);
        a::McpServerOptions options;options.workingDirectory=f.root.path();options.tools.hooks={box.hook()};
        auto server=a::mcpServerOptions(f.registry,f.policy,options);iiMultimodalAgent::mcp::ServerRequestContext context;context.sessionId="connection";
        bool marked=false;for(const auto& row:server.lists.at("tools/list")(context))if(row.object()["name"]=="AskUserQuestion")
            marked=row.object()["_meta"].object()["iisacc/userInteraction"]==true;CTEST_CHECK(marked);
        auto call=server.handlers.at("tools/call");
        auto pending=std::async(std::launch::async,[&]{return call({{"name","AskUserQuestion"},{"arguments",question()}},context);});
        INBOX_WAIT_COMPARE(box.requests().size(),1);
        auto navigating=std::async(std::launch::async,[&]{return call({{"name","navigate"},{"arguments",ii::json::Object{}}},context);});
        const auto independent=navigating.wait_for(std::chrono::seconds(1))==std::future_status::ready;
        box.close();CTEST_CHECK(pending.get()["isError"].flag());CTEST_CHECK(!navigating.get()["isError"].flag());CTEST_CHECK(independent);
    }
    void workerQuestionAppearsAndReceivesGuiAnswer() {
        Fixture f;a::QuestionInbox box(events);auto pending=f.run(box.hook());INBOX_WAIT_COMPARE(box.requests().size(),1);
        const auto request=box.requests().front().object();CTEST_COMPARE(request["session_id"].text(),"owner");
        CTEST_CHECK(box.submit(id(box),{{"Which renderer?","Native C++"}},{{"Which renderer?",ii::json::Object{{"notes","사용자 메모"}}}}));
        auto result=pending.get();CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(result.data["answers"].object()["Which renderer?"],"Native C++");
        CTEST_COMPARE(result.data["annotations"].object()["Which renderer?"].object()["notes"],"사용자 메모");CTEST_CHECK(box.requests().empty());
    }
    void stableSnapshotsDoNotResetTheUi() {
        Fixture f;a::QuestionInbox box(events);auto pending=f.run(box.hook());INBOX_WAIT_COMPARE(box.requests().size(),1);
        agent_ctest::SignalRecorder changed(events,box.requestsChanged);for(int i=0;i<10;++i)box.refresh();CTEST_COMPARE(changed.size(),0);
        const auto first=id(box);CTEST_CHECK(box.submit(first,{}));CTEST_CHECK(!pending.get().isError);CTEST_COMPARE(changed.size(),1);
        CTEST_CHECK(!box.submit(first,{{"Which renderer?","late"}}));CTEST_CHECK(!box.errorString().empty());
    }
    void malformedUiInputDoesNotConsumeTheRequest() {
        Fixture f;a::QuestionInbox box(events);auto pending=f.run(box.hook());INBOX_WAIT_COMPARE(box.requests().size(),1);const auto key=id(box);
        CTEST_CHECK(!box.submit(key,{{"unasked","fake"}}));CTEST_COMPARE(box.requests().size(),1);
        CTEST_CHECK(!box.submit(key,{{"Which renderer?",42}}));CTEST_COMPARE(box.requests().size(),1);
        CTEST_CHECK(box.submit(key,{{"Which renderer?","Desktop"}}));CTEST_CHECK(box.errorString().empty());CTEST_CHECK(!pending.get().isError);
    }
    void concurrentOwnersAreAnsweredIndependently() {
        Fixture f;a::QuestionInbox box(events);auto first=f.run(box.hook(),"first");INBOX_WAIT_COMPARE(box.requests().size(),1);const auto firstId=id(box);
        auto second=f.run(box.hook(),"second");INBOX_WAIT_COMPARE(box.requests().size(),2);CTEST_COMPARE(id(box),firstId);
        const auto secondId=box.requests().back().object()["request_id"].text();
        CTEST_CHECK(box.submit(secondId,{{"Which renderer?","SECOND"}}));CTEST_COMPARE(second.get().data["answers"].object()["Which renderer?"],"SECOND");
        CTEST_COMPARE(box.requests().size(),1);CTEST_COMPARE(id(box),firstId);CTEST_CHECK(box.reject(firstId,"Declined"));CTEST_CHECK(first.get().isError);
    }
    void cancellationExpiryAndDestructionReleaseWorkers() {
        Fixture f;a::QuestionInbox box(events);CancellationToken token;auto pending=f.run(box.hook(),"cancelled",token);
        INBOX_WAIT_COMPARE(box.requests().size(),1);token.cancel();CTEST_THROWS(Error,(void)pending.get());box.refresh();CTEST_CHECK(box.requests().empty());
        a::PermissionRequestsOptions config;config.timeoutMs=100;a::QuestionInbox timed(events,config);
        auto expires=f.run(timed.hook(),"expired");CTEST_CHECK(expires.get().isError);timed.refresh();CTEST_CHECK(timed.requests().empty());
        auto owned=std::make_unique<a::QuestionInbox>(events);auto closing=f.run(owned->hook(),"closing");INBOX_WAIT_COMPARE(owned->requests().size(),1);
        owned.reset();CTEST_CHECK(closing.get().isError);
    }
    void borrowedChannelSurvivesViewDestruction() {
        auto broker=std::make_shared<a::PermissionRequests>();{
            a::QuestionInbox box(events,broker);CTEST_CHECK(box.requests().empty());
        }CTEST_CHECK(!broker->pending()["closed"].flag());
    }
    void sharedChannelPublishesChangesToEachView() {
        Fixture f;auto broker=std::make_shared<a::PermissionRequests>();
        auto first=std::make_unique<a::QuestionInbox>(events,broker);a::QuestionInbox second(events,broker);
        auto pending=f.run(first->hook());
        INBOX_WAIT_COMPARE(first->requests().size(),1);INBOX_WAIT_COMPARE(second.requests().size(),1);
        a::QuestionInbox late(events,broker);CTEST_COMPARE(late.requests().size(),1);
        const auto key=id(second);CTEST_COMPARE(id(*first),key);
        first.reset();
        CTEST_CHECK(second.submit(key,{{"Which renderer?","Native"}}));
        CTEST_COMPARE(second.requests().size(),0);CTEST_CHECK(!pending.get().isError);
        INBOX_WAIT_COMPARE(late.requests().size(),0);agent_ctest::processFor(20);CTEST_COMPARE(second.requests().size(),0);
        CTEST_CHECK(!broker->pending()["closed"].flag());
    }
    void viewCanRetireDuringChangeNotification() {
        Fixture f;auto box=std::make_unique<a::QuestionInbox>(events);auto pending=f.run(box->hook());
        INBOX_WAIT_COMPARE(box->requests().size(),1);const auto key=id(*box);
        box->requestsChanged.subscribe(box->callbacks,[&]{box.reset();});
        CTEST_CHECK(box->submit(key,{}));CTEST_CHECK(!box);CTEST_CHECK(!pending.get().isError);
    }
};
int main(int argc, char** argv)
{
    
    if (argc > 2) { std::cerr << "Expected a case name" << std::endl; return 1; }
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    QuestionInboxTests tests;
    runner.run("nativeViewModelReceivesDeltasAndSendsValidatedReplies", [&] { tests.nativeViewModelReceivesDeltasAndSendsValidatedReplies(); });
    runner.run("nativeViewModelRecoversAMissedRequestEvent", [&] { tests.nativeViewModelRecoversAMissedRequestEvent(); });
    runner.run("retiredNativeBridgeCannotSubmit", [&] { tests.retiredNativeBridgeCannotSubmit(); });
    runner.run("changedRequestCanBeQueriedWithoutReadingTheWholeQueue", [&] { tests.changedRequestCanBeQueriedWithoutReadingTheWholeQueue(); });
    runner.run("idleInboxDoesNotPoll", [&] { tests.idleInboxDoesNotPoll(); });
    runner.run("mcpQuestionWaitDoesNotLockAppMutations", [&] { tests.mcpQuestionWaitDoesNotLockAppMutations(); });
    runner.run("workerQuestionAppearsAndReceivesGuiAnswer", [&] { tests.workerQuestionAppearsAndReceivesGuiAnswer(); });
    runner.run("stableSnapshotsDoNotResetTheUi", [&] { tests.stableSnapshotsDoNotResetTheUi(); });
    runner.run("malformedUiInputDoesNotConsumeTheRequest", [&] { tests.malformedUiInputDoesNotConsumeTheRequest(); });
    runner.run("concurrentOwnersAreAnsweredIndependently", [&] { tests.concurrentOwnersAreAnsweredIndependently(); });
    runner.run("cancellationExpiryAndDestructionReleaseWorkers", [&] { tests.cancellationExpiryAndDestructionReleaseWorkers(); });
    runner.run("borrowedChannelSurvivesViewDestruction", [&] { tests.borrowedChannelSurvivesViewDestruction(); });
    runner.run("sharedChannelPublishesChangesToEachView", [&] { tests.sharedChannelPublishesChangesToEachView(); });
    runner.run("viewCanRetireDuringChangeNotification", [&] { tests.viewCanRetireDuringChangeNotification(); });
    return runner.result();
}
