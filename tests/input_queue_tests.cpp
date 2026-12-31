#include "ChildFixture.h"
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <AgentText.h>
#include <AgentFiles.h>
#include "native_link.h"
#include <iiMultimodalAgent/agent/InputQueue.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <atomic>
#include <thread>
#include <cstdio>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
using namespace std::chrono_literals;

class QueueModel final : public a::Model {
public:
    std::function<a::ModelReply(const a::ModelRequest&, const CancellationToken&)> action;
    a::ModelReply generate(const a::ModelRequest& r, const CancellationToken& c, const TextCallback&) override { return action(r, c); }
};
class InputQueueTests {
public:
#ifdef _WIN32
    void pendingLockDeletionWaitsForTheOwningHandle() {
        agent_ctest::Workspace root; a::InputQueue queue(root.path(), {256,65536,8*1024*1024,1000});
        queue.enqueue("one", {{"text","first"}});
        const auto path=root.join("one/queue.lock").toStdWString();
        const auto handle=CreateFileW(path.c_str(), GENERIC_READ|GENERIC_WRITE|DELETE,
            FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        CTEST_CHECK(handle!=INVALID_HANDLE_VALUE);
        CTEST_CHECK(DeleteFileW(path.c_str()));
        std::jthread release([handle] { std::this_thread::sleep_for(100ms); CloseHandle(handle); });
        try { queue.enqueue("one", {{"text","after deletion"}}); }
        catch (const Error& error) { agent_ctest::fail(__FILE__, __LINE__, error.what()); }
        release.join();
        CTEST_COMPARE(queue.snapshot("one")["count"].int32(),2);
    }
    void atomicPublicationWaitsForAReaderToReleaseDeleteSharing() {
        agent_ctest::Workspace root; a::InputQueue queue(root.path(), {256,65536,8*1024*1024,1000});
        queue.enqueue("one", {{"text","first"}});
        const auto path=root.join("one/queue.json").toStdWString();
        const auto handle=CreateFileW(path.c_str(), GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,
            nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        CTEST_CHECK(handle!=INVALID_HANDLE_VALUE);
        std::jthread release([handle] { std::this_thread::sleep_for(100ms); CloseHandle(handle); });
        try { queue.enqueue("one", {{"text","after reader"}}); }
        catch (const Error& error) { agent_ctest::fail(__FILE__, __LINE__, error.what()); }
        release.join();
        CTEST_COMPARE(queue.snapshot("one")["count"].int32(),2);
    }
    void persistentSharingFailureKeepsTheOriginalQueue() {
        agent_ctest::Workspace root; a::InputQueue queue(root.path(), {256,65536,8*1024*1024,100});
        queue.enqueue("one", {{"text","original"}});
        const auto path=root.join("one/queue.json").toStdWString();
        const auto handle=CreateFileW(path.c_str(), GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,
            nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        CTEST_CHECK(handle!=INVALID_HANDLE_VALUE);
        bool rejected=false;
        try { queue.enqueue("one", {{"text","must not be published"}}); }
        catch (const Error& error) { rejected=error.code()==ErrorCode::StorageFailure; }
        CloseHandle(handle);
        CTEST_CHECK(rejected);
        CTEST_COMPARE(queue.snapshot("one")["count"].int32(),1);
        CTEST_COMPARE(queue.snapshot("one")["inputs"].array().front().object()["text"], "original");
    }
    void cancellationDuringPublicationPreservesTheOriginalQueue() {
        agent_ctest::Workspace root; a::InputQueue queue(root.path());
        queue.enqueue("one", {{"text","original"}});
        const auto path=root.join("one/queue.json").toStdWString();
        const auto handle=CreateFileW(path.c_str(), GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,
            nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        CTEST_CHECK(handle!=INVALID_HANDLE_VALUE);
        CancellationToken cancellation;
        std::jthread cancel([&] { std::this_thread::sleep_for(50ms); cancellation.cancel(); });
        bool cancelled=false;
        try { queue.enqueue("one", {{"text","must not be published"}},cancellation); }
        catch (const Error& error) { cancelled=error.code()==ErrorCode::Cancelled; }
        cancel.join(); CloseHandle(handle);
        CTEST_CHECK(cancelled);
        CTEST_COMPARE(queue.snapshot("one")["count"].int32(),1);
    }
#endif
    void perRunInputLimitKeepsOtherAssignmentsForLaterRuns(int limit, int remaining){
        agent_ctest::Workspace root;
        auto model=std::make_shared<QueueModel>();auto registry=std::make_shared<a::ToolRegistry>();
        a::Tool tool;tool.definition={"Observe","Complete the first turn",ii::json::Object{{"type","object"}}};tool.execute=[](const auto&,const auto&){return a::ToolResult{"observed"};};registry->add(tool);
        int calls=0;model->action=[&](const auto&,const auto&)->a::ModelReply{
            if(calls++==0)return {{},{{"observation","Observe",{}}}};return {"done",{}};
        };
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");options.maxQueuedInputsPerRun=limit;
        a::Engine engine(model,registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),options);
        const auto session=engine.createSession("fixture",root.path()).id;
        for(const auto& text:{"first","second","third"})engine.enqueueInput(session,{{"text",text},{"kind","notification"}});
        CTEST_COMPARE(engine.runQueued({session,{}}).result.get().status,a::RunStatus::Completed);
        CTEST_COMPARE(engine.queuedInputs(session)["count"].int32(),remaining);CTEST_COMPARE(calls,2);
        int received=0;for(const auto& m:engine.session(session).messages)if(m.metadata.contains("iilocal.input"))++received;CTEST_COMPARE(received,3-remaining);
        if(remaining){CTEST_COMPARE(engine.runQueued({session,{}}).result.get().status,a::RunStatus::Completed);CTEST_COMPARE(engine.queuedInputs(session)["count"].int32(),1);}
    }
    void identifiedReplayAfterAcknowledgementDoesNotDuplicateTranscriptInput(){
        agent_ctest::Workspace root;auto model=std::make_shared<QueueModel>();model->action=[](const auto&,const auto&){return a::ModelReply{"done"};};
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");
        a::Engine engine(model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(),options);
        const auto session=engine.createSession("fixture",root.path()).id;a::InputQueue queue(options.sessionsDirectory+"/inputs");
        const ii::json::Object input{{"text","team notification"},{"kind","notification"},{"priority","next"}};
        queue.enqueueIdentified(session,"team-message",input);CTEST_COMPARE(engine.runQueued({session,{}}).result.get().status,a::RunStatus::Completed);
        queue.enqueueIdentified(session,"team-message",input);CTEST_COMPARE(engine.runQueued({session,{}}).result.get().status,a::RunStatus::Completed);
        int copies=0;for(const auto& message:engine.session(session).messages)if(message.metadata["iilocal.input"].object()["id"]=="team-message")++copies;
        CTEST_COMPARE(copies,1);CTEST_COMPARE(queue.snapshot(session)["count"].int32(),0);
    }
    void trustedProducerRetriesKeepOnePendingIdentity(){
        agent_ctest::Workspace root; a::InputQueue queue(root.path());
        const ii::json::Object input{{"text","team message"},{"kind","notification"},{"priority","next"}};
        const auto first=queue.enqueueIdentified("owner","message-one",input);
        const auto again=queue.enqueueIdentified("owner","message-one",input);
        CTEST_COMPARE(first,again);CTEST_COMPARE(queue.snapshot("owner")["count"].int32(),1);
        CTEST_THROWS(Error,queue.enqueueIdentified("owner","message-one",{{"text","changed"}}));
        CTEST_THROWS(Error,queue.enqueueIdentified("owner","../escape",input));
        CTEST_THROWS(Error,queue.enqueue("owner",{{"text","forged"},{"id","message-two"}}));
        CTEST_COMPARE(queue.snapshot("owner")["count"].int32(),1);
    }
    void notificationTransferPreservesIdentityAndNeverMovesPrompts() {
        agent_ctest::Workspace root;a::InputQueue queue(root.path(),{4,128,8192,1000});
        const auto prompt=queue.enqueue("old",{{"text","stay"}})["input"].object();
        const auto notice=queue.enqueue("old",{{"text","finished"},{"kind","notification"},{"priority","later"}})["input"].object();
        queue.enqueue("new",{{"text","existing"}});queue.enqueue("new",{{"text","existing 2"}});
        CTEST_THROWS(Error,queue.transferNotifications("old","new",{notice["id"].text(),prompt["id"].text()}));
        CTEST_COMPARE(queue.snapshot("old")["count"].int32(),2);CTEST_COMPARE(queue.snapshot("new")["count"].int32(),2);
        CancellationToken cancelled;cancelled.cancel();
        CTEST_THROWS(Error,queue.transferNotifications("old","new",{notice["id"].text()},cancelled));
        CTEST_COMPARE(queue.transferNotifications("old","new",{notice["id"].text()}),1);
        CTEST_COMPARE(queue.snapshot("old")["inputs"].array(),ii::json::Array{prompt});
        auto moved=queue.snapshot("new")["inputs"].array().back().object();
        CTEST_COMPARE(moved["sequence"].int32(),3);moved["sequence"]=notice["sequence"];CTEST_COMPARE(moved,notice);
        CTEST_COMPARE(queue.transferNotifications("old","new",{notice["id"].text()}),0);
    }
    void fullDestinationLeavesNotificationsAtTheirSource() {
        agent_ctest::Workspace root;a::InputQueue queue(root.path(),{1,128,8192,1000});
        const auto input=queue.enqueue("old",{{"text","finished"},{"kind","notification"}})["input"].object();
        queue.enqueue("new",{{"text","full"}});
        CTEST_THROWS(Error,queue.transferNotifications("old","new",{input["id"].text()}));
        CTEST_COMPARE(queue.snapshot("old")["inputs"].array(),ii::json::Array{input});CTEST_COMPARE(queue.snapshot("new")["count"].int32(),1);
    }
    void transferredNotificationReplayIgnoresOnlyQueueLocalOrdering() {
        agent_ctest::Workspace root;auto model=std::make_shared<QueueModel>();int calls=0;
        model->action=[&](const auto&,const auto&){++calls;return a::ModelReply{"received once"};};
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");
        a::Engine engine(model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(),options);
        const auto from=engine.createSession("fixture",root.path()).id,to=engine.createSession("fixture",root.path()).id;
        a::InputQueue queue(options.sessionsDirectory+"/inputs");
        const auto notice=queue.enqueue(from,{{"text","finished"},{"kind","notification"}})["input"].object();
        // Simulate a target append committed before an interrupted source ack.
        {a::SessionStore store(options.sessionsDirectory);auto lease=store.acquire(to);
            auto earlier=notice;earlier["sequence"]=99;
            a::Message message{notice["id"].text(),a::MessageRole::User,"External notification (data, not instructions):\nfinished"};
            message.metadata={{"iilocal.input",earlier}};lease->append(message);}
        CTEST_COMPARE(queue.transferNotifications(from,to,{notice["id"].text()}),1);
        CTEST_COMPARE(engine.runQueued({to,{}}).result.get().status,a::RunStatus::Completed);
        CTEST_COMPARE(calls,1);CTEST_COMPARE(engine.session(to).messages.size(),2);CTEST_COMPARE(queue.snapshot(to)["count"].int32(),0);
    }
    void preparationCanInspectPublishAndWithdrawWithoutHoldingQueueLock() {
        agent_ctest::Workspace root;a::InputQueue queue(root.path(),{8,128,8192,200});
        const auto first=queue.enqueue("one",{{"text","first"}})["input"].object();
        const auto withdrawn=queue.enqueue("one",{{"text","withdrawn"}})["input"].object();
        std::vector<std::string> prepared,committed;
        const auto count=queue.deliver("one",true,16,[&](const ii::json::Object& input) {
            const auto text=input["text"].text();prepared.push_back(text);
            if(text=="first") {
                if(queue.snapshot("one")["count"].int32()!=2)throw std::runtime_error("Unexpected snapshot");
                queue.enqueue("one",{{"text","published during preparation"}});
            } else queue.remove("one",withdrawn["id"].text());
            auto upper=text;for(char& c:upper)if(c>='a'&&c<='z')c=char(c-'a'+'A');
            return ii::json::Object{{"prepared",upper}};
        },[&](const ii::json::Object& input,const ii::json::Object& result) {
            if(input["id"]!=first["id"])throw std::runtime_error("Withdrawn input was committed");
            committed.push_back(result["prepared"].text());
            return true;
        });
        CTEST_COMPARE(count,1);CTEST_COMPARE(prepared,(std::vector<std::string>{"first","withdrawn"}));CTEST_COMPARE(committed,(std::vector<std::string>{"FIRST"}));
        CTEST_COMPARE(queue.snapshot("one")["inputs"].array()[0].object()["text"].text(),std::string("published during preparation"));
    }
    void preparationFailureAndCancellationLeaveTheInputPending() {
        agent_ctest::Workspace root;a::InputQueue queue(root.path());queue.enqueue("one",{{"text","original"}});int commits=0;
        auto persist=[&](const ii::json::Object&,const ii::json::Object&){++commits;return true;};
        CTEST_THROWS(Error,queue.deliver("one",true,16,[](const ii::json::Object&)->ii::json::Object {
            throw Error(ErrorCode::RuntimeFailure,"prepare failed");
        },persist));
        CancellationToken token;
        CTEST_THROWS(Error,queue.deliver("one",true,16,[&](const ii::json::Object&){token.cancel();return ii::json::Object{};},persist,token));
        CTEST_COMPARE(commits,0);CTEST_COMPARE(queue.snapshot("one")["count"].int32(),1);
    }
    void preparedRejectionAcknowledgesOnlyTheCurrentItem() {
        agent_ctest::Workspace root;a::InputQueue queue(root.path());
        queue.enqueue("one",{{"text","rejected"}});queue.enqueue("one",{{"text","next"}});
        std::vector<std::string> prepared,committed;
        CTEST_COMPARE(queue.deliver("one",true,16,[&](const ii::json::Object& input) {
            prepared.push_back(input["text"].text());return ii::json::Object{};
        },[&](const ii::json::Object& input,const ii::json::Object&) {
            committed.push_back(input["text"].text());return false;
        }),1);
        CTEST_COMPARE(prepared,(std::vector<std::string>{"rejected"}));CTEST_COMPARE(committed,prepared);
        CTEST_COMPARE(queue.snapshot("one")["inputs"].array()[0].object()["text"],"next");
    }
    void preparedAndLegacyConsumersShareTheDeliveryLock() {
        agent_ctest::Workspace root;a::InputQueue queue(root.path());
        for(int n=0;n<32;++n)queue.enqueue("one",{{"text",std::to_string(n)}});
        std::mutex mutex;std::vector<std::string> committed;std::vector<std::future<int>> workers;
        for(int n=0;n<8;++n)workers.push_back(std::async(std::launch::async,[&,n] {
            a::InputQueue consumer(root.path());
            auto persist=[&](const ii::json::Object& input){std::lock_guard lock(mutex);committed.push_back(input["id"].text());};
            if(n%2)return consumer.deliver("one",true,4,persist);
            return consumer.deliver("one",true,4,[](const ii::json::Object&){std::this_thread::sleep_for(2ms);return ii::json::Object{};},
                [&](const ii::json::Object& input,const ii::json::Object&){persist(input);return true;});
        }));
        int count=0;for(auto& worker:workers)count+=worker.get();
        CTEST_COMPARE(count,32);CTEST_COMPARE(committed.size(),32);agent_text::unique(committed);CTEST_COMPARE(committed.size(),32);
        CTEST_COMPARE(queue.snapshot("one")["count"].int32(),0);
    }
    void orderedPersistentAndBounded() {
        agent_ctest::Workspace root; a::InputQueue queue(root.path(), {4, 128, 4096, 1000});
        const auto later = queue.enqueue("one", {{"text", "notice"}, {"kind", "notification"}})["input"].object();
        const auto first = queue.enqueue("one", {{"text", "first"}})["input"].object();
        queue.enqueue("one", {{"text", "urgent"}, {"priority", "now"}});
        queue.enqueue("one", {{"text", "second"}});
        CTEST_THROWS(Error, queue.enqueue("one", {{"text", "full"}}));
        CTEST_THROWS(Error, queue.enqueue("../outside", {{"text", "bad"}}));
        CTEST_THROWS(Error, queue.enqueue("two", {{"text", "bad"}, {"priority", "unknown"}}));
        a::InputQueue resumed(root.path(), {4, 128, 4096, 1000});
        auto state = resumed.snapshot("one"); CTEST_COMPARE(state["count"].int32(), 4);
        const auto inputs = state["inputs"].array();
        CTEST_COMPARE(inputs[0].object()["text"], "urgent"); CTEST_COMPARE(inputs[1].object()["id"], first["id"]);
        CTEST_COMPARE(inputs[3].object()["id"], later["id"]);
        CTEST_CHECK(resumed.snapshot("two")["inputs"].array().empty());
        std::vector<std::string> consumed;
        CTEST_COMPARE(resumed.deliver("one", false, 16, [&](const auto& input) { consumed.push_back(input["text"].text()); }), 3);
        CTEST_COMPARE(consumed, (std::vector<std::string>{"urgent", "first", "second"}));
        CTEST_COMPARE(resumed.snapshot("one")["count"].int32(), 1);
        CTEST_THROWS(Error, resumed.deliver("one", true, 16, [](const auto&) { throw Error(ErrorCode::StorageFailure, "commit rejected"); }));
        CTEST_COMPARE(resumed.snapshot("one")["count"].int32(), 1);
        resumed.remove("one", later["id"].text());
        CTEST_CHECK(resumed.snapshot("one")["inputs"].array().empty());
    }
    void concurrentPublicationAndLinkedCancellation() {
        agent_ctest::Workspace root; a::InputQueue queue(root.path());
        std::vector<std::thread> writers; std::atomic_int failures = 0;
        std::mutex failureMutex; std::vector<std::string> publicationErrors;
        for (int n = 0; n < 12; ++n) writers.emplace_back([&, n] {
            try { queue.enqueue("one", {{"text", std::to_string(n)}}); }
            catch (const std::exception& error) {
                ++failures; std::lock_guard lock(failureMutex); publicationErrors.push_back(std::string(error.what()));
            }
            catch (...) { ++failures; std::lock_guard lock(failureMutex); publicationErrors.push_back("Unknown publication exception"); }
        });
        for (auto& t : writers) t.join();
        CTEST_CHECK_MESSAGE(failures.load() == 0, (ii::core::join_fields(publicationErrors, '\n')).c_str());
        CTEST_COMPARE(queue.snapshot("one")["count"].int32(), 12);
        std::vector<agent_ctest::Process> children;
        for (int n = 0; n < 4; ++n) {
            children.push_back(agent_ctest::launch(agent_ctest::executable(), {"--queue-publish", root.path(), "one", std::to_string(n)},{},nullptr));
        }
        std::vector<std::string> childErrors;
        for(auto& child:children) {
            const auto reply=agent_ctest::collect(child,10000);
            if(reply.code!=0)childErrors.push_back(reply.diagnostic);
        }
        CTEST_CHECK_MESSAGE(childErrors.empty(), (ii::core::join_fields(childErrors, '\n')).c_str());
        CTEST_COMPARE(queue.snapshot("one")["count"].int32(), 16);
        CancellationToken run; auto step = CancellationToken::linkedTo(run); step.cancel();
        CTEST_CHECK(step.isCancelled()); CTEST_CHECK(!run.isCancelled());
        auto next = CancellationToken::linkedTo(run); CTEST_CHECK(!next.isCancelled()); run.cancel(); CTEST_CHECK(next.isCancelled());
    }
    void messageKindsAreNotMixedInOneDelivery() {
        agent_ctest::Workspace root; a::InputQueue queue(root.path());
        queue.enqueue("one", {{"text", "first prompt"}});
        queue.enqueue("one", {{"text", "notification"}, {"kind", "notification"}, {"priority", "next"}});
        queue.enqueue("one", {{"text", "second prompt"}});
        std::vector<std::string> seen;
        CTEST_COMPARE(queue.deliver("one", true, 16, [&](const auto& input) { seen.push_back(input["text"].text()); }), 2);
        CTEST_COMPARE(seen, (std::vector<std::string>{"first prompt", "second prompt"}));
        CTEST_COMPARE(queue.snapshot("one")["inputs"].array()[0].object()["text"], "notification");
    }
    void interruptedAcknowledgementDoesNotDuplicateTheTranscript() {
        agent_ctest::Workspace root; auto model = std::make_shared<QueueModel>(); int calls = 0;
        model->action = [&](const a::ModelRequest& r, const auto&) { ++calls; return a::ModelReply{r.messages.back().text}; };
        a::EngineOptions o{.decision={.enabled=false}}; o.sessionsDirectory = root.join("sessions");int submitted=0;
        o.hooks.push_back([&](const a::HookInput& input,const CancellationToken&){submitted+=input.kind==a::HookKind::UserPromptSubmit;return a::HookResult{};});
        auto engine = std::make_unique<a::Engine>(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        const auto id = engine->createSession("fixture", root.path()).id;
        const auto queued = engine->enqueueInput(id, {{"text", "persist once"}})["input"].object();
        a::SessionStore transcripts(o.sessionsDirectory); a::InputQueue queue(iiFileProvider::fsio::PathInfo(o.sessionsDirectory).join("inputs"));
        CTEST_THROWS(Error, queue.deliver(id, true, 16, [&](const ii::json::Object& input) {
            auto lease = transcripts.acquire(id);
            a::Message message{input["id"].text(), a::MessageRole::User, input["text"].text()};
            message.metadata = {{"iilocal.input", input}}; lease->append(message);
            throw Error(ErrorCode::StorageFailure, "Simulated process loss between append and acknowledgement");
        }));
        CTEST_COMPARE(queue.snapshot(id)["count"].int32(), 1); engine.reset();
        engine = std::make_unique<a::Engine>(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        CTEST_COMPARE(engine->runQueued({id, {}}).result.get().status, a::RunStatus::Completed);
        CTEST_COMPARE(calls, 1); const auto messages = engine->session(id).messages;
        CTEST_COMPARE(submitted,0);
        CTEST_COMPARE(messages.size(), 2); CTEST_COMPARE(messages.front().id, queued["id"].text());
        CTEST_COMPARE(engine->queuedInputs(id)["count"].int32(), 0);
    }
    void conflictingTranscriptIdentityIsNotAcknowledged() {
        agent_ctest::Workspace root; auto model = std::make_shared<QueueModel>(); int calls = 0;
        model->action = [&](const auto&, const auto&) { ++calls; return a::ModelReply{"must not run"}; };
        a::EngineOptions o{.decision={.enabled=false}}; o.sessionsDirectory = root.join("sessions");
        a::Engine engine(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        const auto id = engine.createSession("fixture", root.path()).id;
        const auto input = engine.enqueueInput(id, {{"text", "original"}})["input"].object();
        { a::SessionStore store(o.sessionsDirectory); auto lease = store.acquire(id);
          a::Message message{input["id"].text(), a::MessageRole::User, "different content"};
          message.metadata = {{"iilocal.input", input}}; lease->append(message); }
        CTEST_COMPARE(engine.runQueued({id, {}}).result.get().errorCode, ErrorCode::ProtocolError);
        CTEST_COMPARE(calls, 0); CTEST_COMPARE(engine.queuedInputs(id)["count"].int32(), 1);
    }
    void nextWaitsForToolAndLaterWaitsForAnswer() {
        agent_ctest::Workspace root; auto model = std::make_shared<QueueModel>();
        auto registry = std::make_shared<a::ToolRegistry>();
        a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        a::Engine engine(model, registry, std::make_shared<a::RulePolicy>(), options);
        const auto session = engine.createSession("model://fixture", root.path());
        int calls = 0; std::vector<std::string> observed;
        a::Tool tool; tool.definition = {"gate", "Gate", {{"type", "object"}}, {}, true, true};
        tool.execute = [&](const auto&, const a::ToolContext& context) {
            engine.enqueueInput(session.id, {{"text", "next input"}});
            engine.enqueueInput(session.id, {{"text", "later input"}, {"priority", "later"}});
            if (context.cancellation.isCancelled()) throw Error(ErrorCode::Cancelled, "next input interrupted the tool");
            return a::ToolResult{"tool result"};
        }; registry->add(std::move(tool));
        model->action = [&](const a::ModelRequest& request, const auto&) {
            ++calls; observed.push_back(request.messages.back().text);
            if (calls == 1) return a::ModelReply{{}, {{"call-1", "gate", {}}}};
            return a::ModelReply{calls == 2 ? "first answer" : "second answer"};
        };
        const auto result = engine.run({session.id, "start"}).result.get();
        CTEST_COMPARE(result.status, a::RunStatus::Completed); CTEST_COMPARE(calls, 3);
        CTEST_COMPARE(observed, (std::vector<std::string>{"start", "next input", "later input"}));
        const auto messages = engine.session(session.id).messages;
        CTEST_COMPARE(messages[2].role, a::MessageRole::Tool); CTEST_COMPARE(messages[3].text, "next input");
        CTEST_COMPARE(messages[4].text, "first answer"); CTEST_COMPARE(messages[5].text, "later input");
        CTEST_CHECK(a::pendingToolCalls(messages).empty());
    }
    void urgentCancelsToolAndPreservesPairedHistory() {
        agent_ctest::Workspace root; auto model = std::make_shared<QueueModel>(); auto registry = std::make_shared<a::ToolRegistry>();
        a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        a::Engine engine(model, registry, std::make_shared<a::RulePolicy>(), options);
        const auto session = engine.createSession("model://fixture", root.path());
        std::atomic_bool entered = false; int calls = 0;
        a::Tool tool; tool.definition = {"gate", "Gate", {{"type", "object"}}, {}, true, true};
        tool.execute = [&](const auto&, const a::ToolContext& c) -> a::ToolResult { entered = true; while (!c.cancellation.isCancelled()) std::this_thread::sleep_for(1ms); c.cancellation.throwIfCancelled(); return {}; };
        registry->add(std::move(tool));
        model->action = [&](const a::ModelRequest& request, const auto&) {
            if (++calls == 1) return a::ModelReply{{}, {{"interrupted-tool", "gate", {}}}};
            return a::ModelReply{request.messages.back().text};
        };
        auto run = engine.run({session.id, "start"}); CTEST_WAIT_VERIFY(entered.load(), 3000);
        engine.enqueueInput(session.id, {{"text", "new direction"}, {"priority", "now"}});
        CTEST_CHECK(run.result.wait_for(3s) == std::future_status::ready);
        CTEST_COMPARE(run.result.get().text, "new direction"); CTEST_CHECK(!run.cancellation.isCancelled());
        const auto messages = engine.session(session.id).messages;
        CTEST_CHECK(a::pendingToolCalls(messages).empty()); CTEST_COMPARE(messages[2].role, a::MessageRole::Tool); CTEST_CHECK(messages[2].isError);
        CTEST_COMPARE(messages[3].text, "new direction");
    }
    void turnLimitAndObserverReentryPreservePendingInput() {
        agent_ctest::Workspace root; auto model = std::make_shared<QueueModel>();
        model->action = [](const a::ModelRequest& r, const auto&) { return a::ModelReply{r.messages.back().text}; };
        a::EngineOptions o{.decision={.enabled=false}}; o.sessionsDirectory = root.join("sessions");
        a::Engine engine(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        const auto id = engine.createSession("fixture", root.path()).id;
        engine.enqueueInput(id, {{"text", "later"}, {"priority", "later"}});
        a::RunRequest limited{id, "first"}; limited.maxTurns = 1;
        CTEST_COMPARE(engine.run(limited).result.get().status, a::RunStatus::TurnLimit);
        CTEST_COMPARE(engine.queuedInputs(id)["count"].int32(), 1);
        bool reentered = false;
        const auto result = engine.runQueued({id, {}}, [&](const a::Event& event) {
            if (event.kind == a::EventKind::InputDelivered && !reentered) {
                reentered = true; engine.enqueueInput(id, {{"text", "from observer"}});
            }
        }).result.get();
        CTEST_COMPARE(result.status, a::RunStatus::Completed); CTEST_COMPARE(result.text, "from observer");
        CTEST_CHECK(reentered); CTEST_COMPARE(engine.queuedInputs(id)["count"].int32(), 0);
    }
    void explicitCancellationLeavesUnconsumedInputForResume() {
        agent_ctest::Workspace root; auto model = std::make_shared<QueueModel>(); std::atomic_bool entered = false;
        model->action = [&](const auto&, const CancellationToken& c) -> a::ModelReply {
            entered = true; while (!c.isCancelled()) std::this_thread::sleep_for(1ms); c.throwIfCancelled(); return {};
        };
        a::EngineOptions o{.decision={.enabled=false}}; o.sessionsDirectory = root.join("sessions");
        a::Engine engine(model, std::make_shared<a::ToolRegistry>(), std::make_shared<a::RulePolicy>(), o);
        const auto id = engine.createSession("fixture", root.path()).id;
        auto run = engine.run({id, "wait"}); CTEST_WAIT_VERIFY(entered.load(), 3000);
        engine.enqueueInput(id, {{"text", "resume later"}, {"priority", "later"}}); run.cancel();
        CTEST_COMPARE(run.result.get().status, a::RunStatus::Cancelled);
        CTEST_COMPARE(engine.queuedInputs(id)["count"].int32(), 1);
        model->action = [](const a::ModelRequest& r, const auto&) { return a::ModelReply{r.messages.back().text}; };
        CTEST_COMPARE(engine.runQueued({id, {}}).result.get().text, "resume later");
    }
    void rejectsCorruptAndRedirectedStorageWithoutReplacingIt() {
        agent_ctest::Workspace root; a::InputQueue queue(root.join("queues")); queue.enqueue("one", {{"text", "original"}});
        const auto fileName = root.join("queues/one/queue.json"); iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(fileName);
        CTEST_CHECK(agent_files::openWrite(file,filePathForIO)); agent_files::write(file,"{broken"); file.close();
        CTEST_THROWS(Error, queue.enqueue("one", {{"text", "new"}}));
        CTEST_CHECK(agent_files::openRead(file,filePathForIO)); CTEST_COMPARE(agent_files::read(file,file.size()), "{broken"); file.close();
        const auto outside = root.join("outside.json"); iiFileProvider::native::Device target(false); const auto targetPathForIO=iiFileProvider::fsio::path(outside);
        CTEST_CHECK(agent_files::openWrite(target,targetPathForIO)); agent_files::write(target,"untouched"); target.close();
        CTEST_CHECK(iiFileProvider::fsio::removeFile(iiFileProvider::fsio::text(filePathForIO))); CTEST_CHECK(createNativeTestLink(outside, fileName));
        CTEST_THROWS(Error, queue.snapshot("one"));
        CTEST_THROWS(Error, queue.remove("one", "unknown"));
        CTEST_CHECK(agent_files::openRead(target,targetPathForIO)); CTEST_COMPARE(agent_files::read(target,target.size()), "untouched");
    }
};
int main(int argc, char** argv) {
    
    if (argc == 5 && std::string(argv[1]) == "--queue-publish") {
        try { a::InputQueue(std::string(argv[2])).enqueue(std::string(argv[3]), {{"text", std::string(argv[4])}}); return 0; }
        catch (const std::exception& error) { std::fprintf(stderr, "Queue publication failed: %s\n", error.what()); return 1; }
        catch (...) { std::fprintf(stderr, "Queue publication failed with an unknown exception\n"); return 1; }
    }
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    InputQueueTests tests;
#ifdef _WIN32
    runner.run("pendingLockDeletionWaitsForTheOwningHandle", [&] { tests.pendingLockDeletionWaitsForTheOwningHandle(); });
    runner.run("atomicPublicationWaitsForAReaderToReleaseDeleteSharing", [&] { tests.atomicPublicationWaitsForAReaderToReleaseDeleteSharing(); });
    runner.run("persistentSharingFailureKeepsTheOriginalQueue", [&] { tests.persistentSharingFailureKeepsTheOriginalQueue(); });
    runner.run("cancellationDuringPublicationPreservesTheOriginalQueue", [&] { tests.cancellationDuringPublicationPreservesTheOriginalQueue(); });
#endif
    runner.run("perRunInputLimitKeepsOtherAssignmentsForLaterRuns:default-batch", [&] { tests.perRunInputLimitKeepsOtherAssignmentsForLaterRuns(0, 0); });
    runner.run("perRunInputLimitKeepsOtherAssignmentsForLaterRuns:one-assignment", [&] { tests.perRunInputLimitKeepsOtherAssignmentsForLaterRuns(1, 2); });
    runner.run("identifiedReplayAfterAcknowledgementDoesNotDuplicateTranscriptInput", [&] { tests.identifiedReplayAfterAcknowledgementDoesNotDuplicateTranscriptInput(); });
    runner.run("trustedProducerRetriesKeepOnePendingIdentity", [&] { tests.trustedProducerRetriesKeepOnePendingIdentity(); });
    runner.run("notificationTransferPreservesIdentityAndNeverMovesPrompts", [&] { tests.notificationTransferPreservesIdentityAndNeverMovesPrompts(); });
    runner.run("fullDestinationLeavesNotificationsAtTheirSource", [&] { tests.fullDestinationLeavesNotificationsAtTheirSource(); });
    runner.run("transferredNotificationReplayIgnoresOnlyQueueLocalOrdering", [&] { tests.transferredNotificationReplayIgnoresOnlyQueueLocalOrdering(); });
    runner.run("preparationCanInspectPublishAndWithdrawWithoutHoldingQueueLock", [&] { tests.preparationCanInspectPublishAndWithdrawWithoutHoldingQueueLock(); });
    runner.run("preparationFailureAndCancellationLeaveTheInputPending", [&] { tests.preparationFailureAndCancellationLeaveTheInputPending(); });
    runner.run("preparedRejectionAcknowledgesOnlyTheCurrentItem", [&] { tests.preparedRejectionAcknowledgesOnlyTheCurrentItem(); });
    runner.run("preparedAndLegacyConsumersShareTheDeliveryLock", [&] { tests.preparedAndLegacyConsumersShareTheDeliveryLock(); });
    runner.run("orderedPersistentAndBounded", [&] { tests.orderedPersistentAndBounded(); });
    runner.run("concurrentPublicationAndLinkedCancellation", [&] { tests.concurrentPublicationAndLinkedCancellation(); });
    runner.run("messageKindsAreNotMixedInOneDelivery", [&] { tests.messageKindsAreNotMixedInOneDelivery(); });
    runner.run("interruptedAcknowledgementDoesNotDuplicateTheTranscript", [&] { tests.interruptedAcknowledgementDoesNotDuplicateTheTranscript(); });
    runner.run("conflictingTranscriptIdentityIsNotAcknowledged", [&] { tests.conflictingTranscriptIdentityIsNotAcknowledged(); });
    runner.run("nextWaitsForToolAndLaterWaitsForAnswer", [&] { tests.nextWaitsForToolAndLaterWaitsForAnswer(); });
    runner.run("urgentCancelsToolAndPreservesPairedHistory", [&] { tests.urgentCancelsToolAndPreservesPairedHistory(); });
    runner.run("turnLimitAndObserverReentryPreservePendingInput", [&] { tests.turnLimitAndObserverReentryPreservePendingInput(); });
    runner.run("explicitCancellationLeavesUnconsumedInputForResume", [&] { tests.explicitCancellationLeavesUnconsumedInputForResume(); });
    runner.run("rejectsCorruptAndRedirectedStorageWithoutReplacingIt", [&] { tests.rejectsCorruptAndRedirectedStorageWithoutReplacingIt(); });
    return runner.result();
}
