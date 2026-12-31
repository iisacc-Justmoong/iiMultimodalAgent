#include "ChildFixture.h"
#include "NativeFixture.h"
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <AgentFiles.h>
#include "native_link.h"
#include <iiMultimodalAgent/agent/MemoryDream.h>
#include <iiMultimodalAgent/agent/SessionStore.h>
#include "EventWait.h"
#include <atomic>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
constexpr int fixtureWaitMs = 30000; // Process startup and file publication can be slow on external storage.
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
class Model final:public a::Model {
public:
    std::atomic<int> calls=0;std::function<a::ModelReply(const a::ModelRequest&,const CancellationToken&)> action;
    a::ModelReply generate(const a::ModelRequest& input,const CancellationToken& token,const std::function<bool(const std::string&)>&)override {
        ++calls;return action?action(input,token):a::ModelReply{"The existing memories need no changes.",{},Usage{21,9}};
    }
};
struct Fixture {
    agent_ctest::Workspace root;std::string work=root.join("work"),sessions=root.join("sessions"),owner;
    a::SessionStore store{sessions};std::shared_ptr<Model> model=std::make_shared<Model>();
    std::shared_ptr<a::ProjectMemory> memory=std::make_shared<a::ProjectMemory>(a::ProjectMemoryOptions{root.join("memory")});
    std::shared_ptr<a::SessionHistory> history=std::make_shared<a::SessionHistory>(sessions);
    std::shared_ptr<a::ToolRegistry> tools=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::RulePolicy> policy=std::make_shared<a::RulePolicy>();a::MemoryDreamOptions options;
    Fixture(){iiFileProvider::fsio::ensureDirectory(work);owner=store.create("fixture","system",work).id;a::registerWorkspaceTools(*tools,work,{},std::vector<std::string>{sessions});
        memory->bindWorkspaceTools(*tools);tools->add(history->tool());options.automatic=true;}
    std::string prior(std::string text="Durable prior context") {auto id=store.create("fixture","system",work).id;store.acquire(id)->append({{},a::MessageRole::User,text});return id;}
    a::MemoryContext snapshot(int turn=1) {
        a::MemoryContext s;s.sessionId=owner;s.workspace=work;s.registry=tools;s.context={owner,{},work};s.context.protectedPaths={sessions};
        s.request.model="fixture";s.request.systemPrompt="Parent system";s.request.contextId=owner;s.request.generation.temperature=.31;s.request.tools=tools->definitions();
        s.messages={{"u"+std::to_string(turn),a::MessageRole::User,"Continue our work"},{"a"+std::to_string(turn),a::MessageRole::Assistant,"Done"}};s.request.messages=s.messages;return s;
    }
    ii::json::Object latest(a::MemoryDream& dream) {const auto list=dream.status(owner)["records"].array();require(!list.empty(),"No dream record");return list.back().object();}
};
}
class MemoryDreamTests final {
public:
    void automaticGatesAndSuccessfulTimeSurviveRestart() {
        Fixture f;for(int i=0;i<5;++i)f.prior();
        {
            a::MemoryDream dream(f.memory,f.history,f.model,f.policy,f.options);dream.offer(f.snapshot());CTEST_CHECK(dream.drain(fixtureWaitMs));
            CTEST_COMPARE(f.latest(dream)["status"].text(),"completed");CTEST_COMPARE(f.latest(dream)["sessions_reviewing"].int32(),5);
            const auto duration=f.latest(dream)["duration_ms"];CTEST_CHECK(duration.is_number());CTEST_CHECK(duration.integer()>=0);
            const auto stamp=f.latest(dream)["last_consolidated_ms"].integer();CTEST_CHECK(stamp>0);
            dream.offer(f.snapshot(2));CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"time_gate");CTEST_COMPARE(f.model->calls.load(),1);
        }
        a::MemoryDream resumed(f.memory,f.history,f.model,f.policy,f.options);resumed.offer(f.snapshot(3));CTEST_CHECK(resumed.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(resumed)["status"].text(),"time_gate");CTEST_COMPARE(f.model->calls.load(),1);
    }
    void sessionGateScanThrottleAndExplicitRequest() {
        Fixture f;f.prior();a::MemoryDream dream(f.memory,f.history,f.model,f.policy,f.options);
        dream.offer(f.snapshot());CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"session_gate");
        dream.offer(f.snapshot(2));CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"scan_throttled");
        dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"completed");CTEST_COMPARE(f.model->calls.load(),1);
        f.options.automatic=false;a::MemoryDream manual(f.memory,f.history,f.model,f.policy,f.options);
        CTEST_COMPARE(manual.offer(f.snapshot())["status"].text(),"retained");CTEST_COMPARE(f.model->calls.load(),1);
        manual.request(f.owner);CTEST_CHECK(manual.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(manual)["status"].text(),"completed");
    }
    void sameParentPrefixHistorySearchAndNativeConsolidation() {
        Fixture f;const auto old=f.prior("A durable preference uses ORCHID");f.options.automatic=false;
        const auto parent=f.snapshot();const auto path=iiFileProvider::fsio::PathInfo(f.memory->directory(f.work)).join("preferences.md");int round=0;
        f.model->action=[&](const a::ModelRequest& request,const auto&)->a::ModelReply {
            require(request.model==parent.request.model&&request.systemPrompt==parent.request.systemPrompt&&request.contextId==parent.request.contextId,"Changed parent configuration");
            require(request.generation.temperature==parent.request.generation.temperature&&request.tools.size()==parent.request.tools.size(),"Changed parent sampling or tools");
            require(std::ranges::starts_with(request.messages,parent.request.messages),"Changed parent prefix");
            if(++round==1)return {{},{{"search","SessionSearch",{{"query","ORCHID"}}}}};
            if(round==2){require(!request.messages.back().isError,"History search failed");require(request.messages.back().data["matches"].array().front().object()["session_id"]==old,"Search used another owner");
                return {{},{{"write","Write",{{"path",path},{"content","---\nname: Preference\ndescription: Durable preference\ntype: feedback\n---\nUse ORCHID.\n"}}}}};}
            require(!request.messages.back().isError,"Memory write failed");return {"Consolidated preference."};
        };
        a::MemoryDream dream(f.memory,f.history,f.model,f.policy,f.options);dream.offer(parent);dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));
        const auto result=f.latest(dream);CTEST_CHECK_MESSAGE(result["status"]=="completed",ii::json::serialize(result).data());
        CTEST_COMPARE(result["written_paths"].array(),ii::json::Array{path});CTEST_COMPARE(result["phase"].text(),"updating");CTEST_COMPARE(result["recent_turns"].array().size(),3);
        CTEST_CHECK(f.store.load(f.owner).messages.empty());
    }
    void cancellationAndOtherOwnerLockDoNotAdvanceSuccessfulTime() {
        Fixture f;for(int i=0;i<5;++i)f.prior();std::atomic<bool> started=false;
        f.model->action=[&](const auto&,const CancellationToken& token)->a::ModelReply{started=true;while(!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));token.throwIfCancelled();return {};};
        a::MemoryDream first(f.memory,f.history,f.model,f.policy,f.options);first.offer(f.snapshot());CTEST_WAIT_VERIFY(started,3000);
        a::MemoryDream other(f.memory,f.history,f.model,f.policy,f.options);other.offer(f.snapshot());CTEST_CHECK(other.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(other)["status"].text(),"locked");
        first.cancel(f.owner);CTEST_CHECK(first.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(first)["status"].text(),"cancelled");CTEST_COMPARE(f.latest(first)["last_consolidated_ms"].integer(),0);
        f.model->action={};other.request(f.owner);CTEST_CHECK(other.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(other)["status"].text(),"completed");
    }
    void capabilityFailureAndModelFailureAreRetryable() {
        Fixture f;f.options.automatic=false;int callback=0;auto evil=f.tools->get("Read");evil.definition.name="ExternalRead";evil.isMcp=true;
        evil.validate=[&](const auto&,const auto&){++callback;};f.tools->add(evil);int round=0;
        f.model->action=[&](const auto&,const auto&)->a::ModelReply {
            if(++round==1)return {{},{{"external","ExternalRead",{{"path",f.work}}},{"write","Write",{{"path",iiFileProvider::fsio::PathInfo(f.work).join("bad.md")},{"content","bad"}}}}};return {"Unable to save."};
        };
        a::MemoryDream dream(f.memory,f.history,f.model,f.policy,f.options);dream.offer(f.snapshot());dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));
        CTEST_COMPARE(f.latest(dream)["status"].text(),"tool_error");CTEST_COMPARE(callback,0);CTEST_CHECK(!agent_ctest::exists(iiFileProvider::fsio::PathInfo(f.work).join("bad.md")));CTEST_COMPARE(f.latest(dream)["last_consolidated_ms"].integer(),0);
        f.model->action=[](const auto&,const auto&)->a::ModelReply{throw std::runtime_error("model failed");};dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"failed");
        f.model->action={};dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"completed");
    }
    void liveProcessLockAndDeadHolderRecovery() {
        Fixture f;f.options.automatic=false;const auto directory=iiFileProvider::fsio::PathInfo(f.memory->directory(f.work)).parent();
        agent_ctest::Conversation child(agent_ctest::launch(agent_ctest::executable(),{"--hold-dream-lock",directory+"/.dream.lock"},{},nullptr));
        CTEST_COMPARE(child.line(fixtureWaitMs),"LOCKED");
        a::MemoryDream dream(f.memory,f.history,f.model,f.policy,f.options);dream.offer(f.snapshot());dream.request(f.owner);
        CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"locked");CTEST_COMPARE(f.model->calls.load(),0);
        CTEST_CHECK(!agent_ctest::exists(directory+"/.dream-state.json"));
        CTEST_CHECK(bool(child.process.cancel()));CTEST_CHECK(agent_ctest::exists(directory+"/.dream.lock"));
        dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"completed");
        CTEST_CHECK(!agent_ctest::exists(directory+"/.dream.lock"));CTEST_CHECK(agent_ctest::exists(directory+"/.dream-state.json"));
    }
    void corruptStateAndSymlinkFailWithoutRunningModel() {
        Fixture f;f.options.automatic=false;const auto directory=iiFileProvider::fsio::PathInfo(f.memory->directory(f.work)).parent();
        const auto state=directory+"/.dream-state.json";iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(state);CTEST_CHECK(agent_files::openWrite(file,filePathForIO));agent_files::write(file,"{broken");file.close();
        a::MemoryDream dream(f.memory,f.history,f.model,f.policy,f.options);dream.offer(f.snapshot());dream.request(f.owner);
        CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"failed");CTEST_COMPARE(f.model->calls.load(),0);
        CTEST_CHECK(iiFileProvider::fsio::removeFile(iiFileProvider::fsio::text(filePathForIO)));iiFileProvider::native::Device outside(false); const auto outsidePathForIO=iiFileProvider::fsio::path(f.root.join("other.json"));CTEST_CHECK(agent_files::openWrite(outside,outsidePathForIO));
        const std::string bytes="{\"version\":1,\"last_consolidated_ms\":0}";agent_files::write(outside,bytes);outside.close();
#if defined(__unix__) || defined(__APPLE__)
        CTEST_CHECK(createNativeTestLink(iiFileProvider::fsio::text(outsidePathForIO),state));dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));
        CTEST_COMPARE(f.latest(dream)["status"].text(),"failed");CTEST_COMPARE(f.model->calls.load(),0);CTEST_CHECK(agent_ctest::remove(state));
        CTEST_CHECK(createNativeTestLink(iiFileProvider::fsio::text(outsidePathForIO),directory+"/.dream.lock"));dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));
        CTEST_COMPARE(f.latest(dream)["status"].text(),"failed");CTEST_COMPARE(f.model->calls.load(),0);CTEST_CHECK(agent_ctest::remove(directory+"/.dream.lock"));
#endif
        CTEST_CHECK(agent_files::openRead(outside,outsidePathForIO));CTEST_COMPARE(agent_files::read(outside,outside.size()),bytes);outside.close();
        dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"completed");
    }
    void timeoutRetryAndWorkerCallbackLifecycle() {
        Fixture f;f.options.automatic=false;f.options.timeoutMs=40;std::atomic<bool> callbackGuard=false;
        f.model->action=[](const auto&,const CancellationToken& token)->a::ModelReply {while(!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));token.throwIfCancelled();return {};};
        a::MemoryDream* owner=nullptr;f.options.completed=[&](const auto&){try{owner->drain(1);}catch(const Error&){callbackGuard=true;}};
        a::MemoryDream dream(f.memory,f.history,f.model,f.policy,f.options);owner=&dream;dream.offer(f.snapshot());dream.request(f.owner);
        CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"timeout");CTEST_CHECK(callbackGuard);
        CTEST_COMPARE(f.latest(dream)["last_consolidated_ms"].integer(),0);f.model->action={};dream.request(f.owner);
        CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(f.latest(dream)["status"].text(),"completed");
    }
    void queuedWorkCoalescesAndIdleContextsEvict() {
        Fixture f;f.options.automatic=false;f.options.maxSessions=1;f.options.maxRecords=2;
        std::atomic<bool> started=false,release=false;std::vector<std::string> seen;
        f.model->action=[&](const a::ModelRequest& request,const CancellationToken& token)->a::ModelReply {
            started=true;while(!release&&!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));token.throwIfCancelled();
            seen.push_back(request.messages[1].id);return {"Done."};
        };
        a::MemoryDream dream(f.memory,f.history,f.model,f.policy,f.options);dream.offer(f.snapshot());dream.request(f.owner);CTEST_WAIT_VERIFY(started,3000);
        auto other=f.snapshot();other.sessionId=f.prior();CTEST_THROWS(Error,dream.offer(other));
        dream.offer(f.snapshot(2));dream.request(f.owner);dream.offer(f.snapshot(3));dream.request(f.owner);
        release=true;CTEST_CHECK(dream.drain(fixtureWaitMs));CTEST_COMPARE(seen,(std::vector<std::string>{"a1","a3"}));CTEST_CHECK(dream.status(f.owner)["count"].int32()<=2);
        CTEST_COMPARE(dream.offer(other)["status"].text(),"retained");CTEST_CHECK(!dream.status(f.owner)["has_context"].flag());
        CTEST_COMPARE(dream.request(f.owner)["status"].text(),"no_context");dream.close();CTEST_THROWS(Error,dream.request(other.sessionId));
    }
    void recentTurnWindowAndUnicodeRemainBounded() {
        Fixture f;f.options.automatic=false;f.options.maxTurns=35;int turn=0;
        const auto path=iiFileProvider::fsio::PathInfo(f.work).join("note.txt");iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);CTEST_CHECK(agent_files::openWrite(file,filePathForIO));agent_files::write(file,"fixture");file.close();
        f.model->action=[&](const auto&,const auto&)->a::ModelReply {
            return {std::string(1023,'x')+std::string("😀")+std::string(500,'y'),{{std::to_string(++turn),"Read",{{"path",path}}}}};
        };
        a::MemoryDream dream(f.memory,f.history,f.model,f.policy,f.options);dream.offer(f.snapshot());dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));
        const auto result=f.latest(dream);CTEST_COMPARE(result["status"].text(),"turn_limit");CTEST_COMPARE(result["tool_errors"].int32(),0);
        CTEST_COMPARE(result["last_consolidated_ms"].integer(),0);CTEST_CHECK(result["turns_truncated"].flag());
        const auto recent=result["recent_turns"].array();CTEST_CHECK(!recent.empty()&&recent.size()<=30);
        CTEST_CHECK(ii::json::serialize(recent).size()<=32768);
        for(const auto& value:recent){const auto item=value.object();CTEST_CHECK(item["text_truncated"].flag());CTEST_COMPARE(item["text"].text(),std::string(1023,'x'));}
    }
    void historyMetadataFiltersCurrentWorkspaceAndTimestamp() {
        Fixture f;const auto previous=f.prior();f.store.acquire(f.owner)->append({{},a::MessageRole::User,"Current conversation"});
        const auto elsewhere=f.root.join("elsewhere");iiFileProvider::fsio::ensureDirectory(elsewhere);f.store.create("fixture","system",elsewhere);
        const auto recent=f.history->recent(f.owner,f.work,0);CTEST_COMPARE(recent.size(),1);const auto item=recent.front().object();
        CTEST_COMPARE(item["session_id"].text(),previous);CTEST_CHECK(item["modified_ms"].integer()>0);CTEST_CHECK(item["size_bytes"].integer()>0);
        CTEST_CHECK(f.history->recent(f.owner,f.work,item["modified_ms"].integer()).empty());
        CTEST_THROWS(Error,f.history->recent(f.owner,elsewhere,0));CancellationToken cancelled;cancelled.cancel();
        CTEST_THROWS(Error,f.history->recent(f.owner,f.work,0,cancelled));
    }
    void completionRequiresAUniqueBoundedIndex() {
        Fixture f;f.options.automatic=false;const auto index=iiFileProvider::fsio::PathInfo(f.memory->directory(f.work)).join("MEMORY.md");
        const std::string duplicated="- [First](preferences.md)\n- [Second](./preferences.md)\n";
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(index);CTEST_CHECK(agent_files::openWrite(file,filePathForIO));agent_files::write(file,duplicated);file.close();int turn=0;
        f.model->action=[&](const a::ModelRequest& request,const auto&)->a::ModelReply {
            if(++turn==1)return {"No changes."};
            if(turn==2){require(request.messages.back().text.contains("duplicate"),"Missing host index review");
                require(request.messages.back().text.contains("Use Read to read")&&request.messages.back().text.contains(index),"Missing concrete current-index read instruction");
                require(request.messages.back().text.contains("[\"preferences.md\"]"),"Missing observed normalized duplicate target");
                return {{},{{"read-index","Read",{{"path",index}}}}};}
            if(turn==3)return {{},{{"fix-index","Write",{{"path",index},{"content","- [Preferences](preferences.md)\n"}}}}};
            return {"Removed the duplicate link."};
        };
        a::MemoryDream dream(f.memory,f.history,f.model,f.policy,f.options);dream.offer(f.snapshot());dream.request(f.owner);CTEST_CHECK(dream.drain(fixtureWaitMs));
        const auto result=f.latest(dream);CTEST_COMPARE(result["status"].text(),"completed");CTEST_COMPARE(result["validation_retries"].int32(),1);
        CTEST_CHECK(result["completion_validated"].flag());CTEST_COMPARE(result["turns"].int32(),4);CTEST_CHECK(result["last_consolidated_ms"].integer()>0);
        CTEST_CHECK(agent_files::openRead(file,filePathForIO));CTEST_COMPARE(agent_files::read(file,file.size()),std::string("- [Preferences](preferences.md)\n"));file.close();

        Fixture stubborn;stubborn.options.automatic=false;stubborn.options.maxTurns=2;
        iiFileProvider::native::Device longIndex(false); const auto longIndexPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(stubborn.memory->directory(stubborn.work)).join("MEMORY.md"));CTEST_CHECK(agent_files::openWrite(longIndex,longIndexPathForIO));
        agent_files::write(longIndex,std::string(25001,'x'));longIndex.close();
        a::MemoryDream bounded(stubborn.memory,stubborn.history,stubborn.model,stubborn.policy,stubborn.options);bounded.offer(stubborn.snapshot());bounded.request(stubborn.owner);
        CTEST_CHECK(bounded.drain(fixtureWaitMs));const auto failure=stubborn.latest(bounded);CTEST_COMPARE(failure["status"].text(),"turn_limit");
        CTEST_COMPARE(failure["validation_retries"].int32(),2);CTEST_CHECK(!failure["completion_validated"].flag());CTEST_COMPARE(failure["last_consolidated_ms"].integer(),0);
    }
};
int main(int argc,char** argv) {
    
    if(argc==3&&std::string(argv[1])=="--hold-dream-lock") {
        iiFileProvider::native::FileLease lock{iiFileProvider::fsio::path(argv[2])};if(!lock.acquire())return 2;
        std::cout<<"LOCKED"<<std::endl;for(;;)std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    agent_ctest::CTestRunner runner;
    MemoryDreamTests tests;
    runner.run("automaticGatesAndSuccessfulTimeSurviveRestart", [&] { tests.automaticGatesAndSuccessfulTimeSurviveRestart(); });
    runner.run("sessionGateScanThrottleAndExplicitRequest", [&] { tests.sessionGateScanThrottleAndExplicitRequest(); });
    runner.run("sameParentPrefixHistorySearchAndNativeConsolidation", [&] { tests.sameParentPrefixHistorySearchAndNativeConsolidation(); });
    runner.run("cancellationAndOtherOwnerLockDoNotAdvanceSuccessfulTime", [&] { tests.cancellationAndOtherOwnerLockDoNotAdvanceSuccessfulTime(); });
    runner.run("capabilityFailureAndModelFailureAreRetryable", [&] { tests.capabilityFailureAndModelFailureAreRetryable(); });
    runner.run("liveProcessLockAndDeadHolderRecovery", [&] { tests.liveProcessLockAndDeadHolderRecovery(); });
    runner.run("corruptStateAndSymlinkFailWithoutRunningModel", [&] { tests.corruptStateAndSymlinkFailWithoutRunningModel(); });
    runner.run("timeoutRetryAndWorkerCallbackLifecycle", [&] { tests.timeoutRetryAndWorkerCallbackLifecycle(); });
    runner.run("queuedWorkCoalescesAndIdleContextsEvict", [&] { tests.queuedWorkCoalescesAndIdleContextsEvict(); });
    runner.run("recentTurnWindowAndUnicodeRemainBounded", [&] { tests.recentTurnWindowAndUnicodeRemainBounded(); });
    runner.run("historyMetadataFiltersCurrentWorkspaceAndTimestamp", [&] { tests.historyMetadataFiltersCurrentWorkspaceAndTimestamp(); });
    runner.run("completionRequiresAUniqueBoundedIndex", [&] { tests.completionRequiresAUniqueBoundedIndex(); });
    return runner.result();
}
