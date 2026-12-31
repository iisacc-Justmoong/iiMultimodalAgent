#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <chrono>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/MemoryExtraction.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <atomic>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool ok,const char* message){if(!ok)throw std::runtime_error(message);}
class Model final:public a::Model {
public:
    std::function<a::ModelReply(const a::ModelRequest&,const CancellationToken&)> action;
    std::atomic<int> calls=0;
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken& token,const std::function<bool(const std::string&)>&)override {
        ++calls;return action?action(request,token):a::ModelReply{"No durable facts to store.",{},Usage{12,8}};
    }
};
struct Fixture {
    agent_ctest::Workspace root;std::string work=root.join("work");
    std::shared_ptr<Model> model=std::make_shared<Model>();
    std::shared_ptr<a::ToolRegistry> tools=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::RulePolicy> policy=std::make_shared<a::RulePolicy>();
    std::shared_ptr<a::ProjectMemory> memory;
    a::MemoryExtractionOptions options;
    Fixture(){iiFileProvider::fsio::ensureDirectory(work);memory=std::make_shared<a::ProjectMemory>(a::ProjectMemoryOptions{root.join("memory")});
        a::registerWorkspaceTools(*tools,work,{},std::vector<std::string>{root.join("private")});memory->bindWorkspaceTools(*tools);options.enabled=true;}
    a::MemoryExtractionSnapshot snapshot(std::string session="parent",int turns=1) {
        a::MemoryExtractionSnapshot value;value.sessionId=session;value.workspace=work;value.registry=tools->snapshot();
        value.request.model="fixture";value.request.contextId=session;value.request.systemPrompt="Host system stays identical";
        value.request.generation.maxTokens=700;value.request.generation.temperature=0.42;value.request.enableThinking=true;
        value.request.tools=tools->definitions();value.request.messages.push_back({"host",a::MessageRole::User,"Host context"});
        for(int i=0;i<turns;++i){value.messages.push_back({"u"+std::to_string(i),a::MessageRole::User,"Use Korean in future reports."});
            value.messages.push_back({"a"+std::to_string(i),a::MessageRole::Assistant,"Understood."});}
        value.request.messages.append_range(value.messages);value.context={session,{},work};return value;
    }
    ii::json::Object latest(a::MemoryExtraction& extraction,std::string id="parent") {
        const auto records=extraction.status(id)["records"].array();require(!records.empty(),"No extraction record");return records.back().object();
    }
    std::string note(std::string name="preference.md"){return iiFileProvider::fsio::PathInfo(memory->directory(work)).join(name);}
};
}
class MemoryExtractionTests {
public:
    void identicalParentPrefixNativeWriteAndNoForkTranscript() {
        Fixture f;const auto parent=f.snapshot();const auto path=f.note();std::atomic<int> round=0;
        f.model->action=[&](const a::ModelRequest& input,const CancellationToken&)->a::ModelReply {
            require(input.model==parent.request.model&&input.systemPrompt==parent.request.systemPrompt,"Changed model or system");
            require(input.enableThinking==parent.request.enableThinking&&input.generation.maxTokens==700&&input.generation.temperature==parent.request.generation.temperature,"Changed generation settings");
            require(std::ranges::starts_with(input.messages,parent.request.messages),"Changed parent message prefix");
            require(input.tools.size()==parent.request.tools.size(),"Changed advertised tool prefix");
            require(input.messages[parent.request.messages.size()].metadata.contains("iilocal.memory_extraction"),"Missing extraction provenance");
            if(++round==1)return {{},{{"save","Write",{{"path",path},{"content","---\nname: Report language\ndescription: Use Korean for reports\ntype: feedback\n---\nWrite reports in Korean.\n"}}}},Usage{23,10}};
            require(!input.messages.back().isError,"Native memory write failed");return {"Saved the report language preference.",{},Usage{27,8}};
        };
        a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options);
        CTEST_COMPARE(extraction.offer(parent)["status"].text(),"queued");CTEST_CHECK(extraction.drain(5000));
        const auto result=f.latest(extraction);CTEST_CHECK_MESSAGE(result["status"]=="completed",ii::json::serialize(result).data());CTEST_COMPARE(result["new_message_count"].int32(),2);
        CTEST_COMPARE(result["written_paths"].array(),ii::json::Array{path});CTEST_COMPARE(result["saved_topics"].array(),ii::json::Array{path});
        CTEST_COMPARE(result["usage"].object()["generated_tokens"].int32(),18);CTEST_CHECK(agent_ctest::exists(path));
        CTEST_COMPARE(extraction.status("parent")["cursor"].text(),"a0");CTEST_COMPARE(extraction.request("parent")["status"].text(),"up_to_date");
        CTEST_CHECK(!agent_ctest::exists(f.root.join("sessions")));
    }
    void latestPendingCoalescesAndRecalculatesCursor() {
        Fixture f;std::atomic<bool> entered=false,release=false;std::vector<int> counts;
        f.model->action=[&](const a::ModelRequest& input,const CancellationToken& token)->a::ModelReply {
            for(const auto& m:input.messages)if(m.metadata.contains("iilocal.memory_extraction"))counts.push_back(m.metadata["iilocal.memory_extraction"].object()["new_message_count"].int32());
            if(!entered.exchange(true))while(!release){token.throwIfCancelled();std::this_thread::sleep_for(std::chrono::milliseconds(1));}
            return {"No new durable fact.",{}};
        };
        a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options);extraction.offer(f.snapshot());CTEST_WAIT_VERIFY(entered,3000);
        const auto old=extraction.offer(f.snapshot("parent",2));const auto newest=extraction.offer(f.snapshot("parent",3));
        CTEST_CHECK(old["job_id"]!=newest["job_id"]);CTEST_CHECK(!extraction.drain(5));release=true;CTEST_CHECK(extraction.drain(5000));
        CTEST_COMPARE(f.model->calls.load(),2);CTEST_COMPARE(counts,std::vector<int>({2,4}));CTEST_COMPARE(extraction.status("parent")["cursor"].text(),"a2");
        const auto records=extraction.status("parent")["records"].array();CTEST_CHECK(std::any_of(records.begin(),records.end(),[](auto v){return v.object()["status"]=="superseded";}));
    }
    void failedAttemptCanRetryAndMissingCursorAfterCompactionUsesVisibleRange() {
        Fixture f;f.model->action=[](const auto&,const auto&)->a::ModelReply{throw std::runtime_error("Transient runtime failure");};
        a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options);extraction.offer(f.snapshot());CTEST_CHECK(extraction.drain(5000));
        CTEST_COMPARE(f.latest(extraction)["status"].text(),"failed");CTEST_CHECK(extraction.status("parent")["cursor"].text().empty());
        f.model->action={};extraction.request("parent");CTEST_CHECK(extraction.drain(5000));CTEST_COMPARE(f.latest(extraction)["status"].text(),"completed");
        auto compacted=f.snapshot();compacted.messages={{"new-u",a::MessageRole::User,"A new durable preference"},{"new-a",a::MessageRole::Assistant,"Done"}};
        compacted.request.messages=compacted.messages;extraction.offer(compacted);CTEST_CHECK(extraction.drain(5000));
        CTEST_COMPARE(f.latest(extraction)["new_message_count"].int32(),2);CTEST_COMPARE(extraction.status("parent")["cursor"].text(),"new-a");
    }
    void attemptedDirectMemoryWriteSkipsEvenWhenItsToolResultFailed() {
        Fixture f;auto parent=f.snapshot();parent.messages.insert(parent.messages.begin()+1,{"attempt",a::MessageRole::Assistant,{},{{"write","Write",{{"path",f.note()},{"content","fact"}}}}});
        a::Message failure{"result",a::MessageRole::Tool,"Denied"};failure.toolCallId="write";failure.isError=true;parent.messages.insert(parent.messages.begin()+2,failure);
        parent.request.messages=parent.messages;a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options);
        CTEST_COMPARE(extraction.offer(parent)["status"].text(),"skipped_direct_write");CTEST_COMPARE(f.model->calls.load(),0);
        CTEST_COMPARE(extraction.status("parent")["cursor"].text(),"a0");
    }
    void capabilitiesDenyMcpBeforeValidationAndWritesOutsideOwnedMemory() {
        Fixture f;std::atomic<int> foreign=0;auto mcp=f.tools->get("Read");mcp.definition.name="RemoteRead";mcp.isMcp=true;
        mcp.validate=[&](const auto&,const auto&){++foreign;};mcp.execute=[&](const auto&,const auto&){++foreign;return a::ToolResult{};};f.tools->add(mcp);
        int round=0;f.model->action=[&](const a::ModelRequest& input,const CancellationToken&)->a::ModelReply {
            if(++round==1)return {{},{{"remote","RemoteRead",{{"path",f.note()}}},{"escape","Write",{{"path",iiFileProvider::fsio::PathInfo(f.work).join("changed.txt")},{"content","bad"}}}}};
            require(input.messages.back().isError&&input.messages[input.messages.size()-2].isError,"Capability escaped extraction boundary");return {"Nothing saved.",{}};
        };
        a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options);extraction.offer(f.snapshot());CTEST_CHECK(extraction.drain(5000));
        CTEST_COMPARE(foreign.load(),0);CTEST_CHECK(!agent_ctest::exists(iiFileProvider::fsio::PathInfo(f.work).join("changed.txt")));CTEST_CHECK(f.latest(extraction)["saved_topics"].array().empty());
    }
    void cancellationIsIndependentFromParentAndCloseJoins() {
        Fixture f;std::atomic<bool> started=false,cancelled=false;
        f.model->action=[&](const auto&,const CancellationToken& token)->a::ModelReply {started=true;while(!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));cancelled=true;token.throwIfCancelled();return {};};
        a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options);auto parent=f.snapshot();const auto token=parent.context.cancellation;
        extraction.offer(parent);CTEST_WAIT_VERIFY(started,3000);token.cancel();CTEST_CHECK(!extraction.drain(5));CTEST_CHECK(!cancelled);
        extraction.cancel("parent");CTEST_CHECK(extraction.drain(3000));CTEST_CHECK(cancelled);CTEST_COMPARE(f.latest(extraction)["status"].text(),"cancelled");
        extraction.close();CTEST_THROWS(Error,extraction.request("parent"));
    }
    void copiedReadObservationsAreFrozenAndCannotWriteBackToParentCache() {
        Fixture f;f.memory->bindWorkspaceTools(*f.tools);const auto path=f.note();iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);CTEST_CHECK(agent_files::openWrite(file,filePathForIO));agent_files::write(file,"old fact");file.close();
        a::ToolContext parent{"parent",{},f.work};a::ToolRunner runner(f.tools,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        CTEST_CHECK(!runner.run({"read","Read",{{"path",path}}},parent).isError);
        int round=0;f.model->action=[&](const a::ModelRequest& request,const auto&)->a::ModelReply {
            if(++round==1)return {{},{{"edit","Edit",{{"path",path},{"old_string","old fact"},{"new_string","new fact"}}}}};
            require(!request.messages.back().isError,"Parent read observation was not inherited");return {"Done",{}};
        };
        a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options);extraction.offer(f.snapshot());CTEST_CHECK(extraction.drain(5000));
        CTEST_COMPARE(f.latest(extraction)["status"].text(),"completed");
        // The child edit must not update the parent's original digest.
        CTEST_CHECK(runner.run({"parent-edit","Edit",{{"path",path},{"old_string","new fact"},{"new_string","bad update"}}},parent).isError);
    }
    void explicitDenyAskAndHookRewritesCannotExpandMemoryWrites() {
        for(const auto behavior:{a::PermissionBehavior::Deny,a::PermissionBehavior::Ask}) {
            Fixture f;f.policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass,std::vector<a::PermissionRule>{{"Write",behavior}});
            int round=0;f.model->action=[&](const a::ModelRequest& request,const auto&)->a::ModelReply {
                if(++round==1)return {{},{{"save","Write",{{"path",f.note()},{"content","fact"}}}}};
                require(request.messages.back().isError,"Explicit rule bypassed");return {"Denied",{}};
            };
            a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options);extraction.offer(f.snapshot());CTEST_CHECK(extraction.drain(5000));
            CTEST_CHECK(!agent_ctest::exists(f.note()));CTEST_COMPARE(f.latest(extraction)["tool_errors"].int32(),1);
        }
        Fixture f;int round=0;f.model->action=[&](const a::ModelRequest& request,const auto&)->a::ModelReply {
            if(++round==1)return {{},{{"save","Write",{{"path",f.note()},{"content","fact"}}}}};
            require(request.messages.back().isError,"Hook escaped owned memory");return {"Denied",{}};
        };
        const auto outside=iiFileProvider::fsio::PathInfo(f.work).join("outside.md");a::Hook hook=[&](const a::HookInput& input,const auto&) {
            a::HookResult result;if(input.kind==a::HookKind::BeforeTool){auto args=input.call.arguments;args["path"]=outside;result.updatedArguments=args;
                result.permission=a::PermissionDecision{a::PermissionBehavior::Allow,"Host hook"};}return result;};
        a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options,{hook});extraction.offer(f.snapshot());CTEST_CHECK(extraction.drain(5000));CTEST_CHECK(!agent_ctest::exists(outside));
    }
    void boundedTurnsTimeoutCadenceAndContextRetention() {
        Fixture f;f.options.everyTurns=2;f.options.maxSessions=1;f.options.maxRecords=1;
        a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options);
        CTEST_COMPARE(extraction.offer(f.snapshot())["status"].text(),"throttled");extraction.offer(f.snapshot("parent",2));CTEST_CHECK(extraction.drain(5000));
        CTEST_COMPARE(f.model->calls.load(),1);extraction.offer(f.snapshot("another"));CTEST_COMPARE(extraction.request("parent")["status"].text(),"no_context");
        extraction.request("another");CTEST_CHECK(extraction.drain(5000));CTEST_CHECK(extraction.status("parent")["records"].array().empty());
        Fixture slow;slow.options.timeoutMs=15;slow.model->action=[](const auto&,const CancellationToken& token)->a::ModelReply {while(!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));token.throwIfCancelled();return {};};
        a::MemoryExtraction timed(slow.memory,slow.model,slow.policy,slow.options);timed.offer(slow.snapshot());CTEST_CHECK(timed.drain(3000));CTEST_COMPARE(slow.latest(timed)["status"].text(),"timeout");
        Fixture loop;loop.model->action=[&](const auto&,const auto&)->a::ModelReply{return {{},{{"glob"+std::to_string(loop.model->calls),"Glob",{{"pattern","*.md"},{"path",loop.memory->directory(loop.work)}}}}};};
        a::MemoryExtraction limited(loop.memory,loop.model,loop.policy,loop.options);limited.offer(loop.snapshot());CTEST_CHECK(limited.drain(5000));
        CTEST_COMPARE(loop.latest(limited)["status"].text(),"turn_limit");CTEST_COMPARE(loop.model->calls.load(),5);CTEST_CHECK(limited.status("parent")["cursor"].text().empty());
    }
    void nativeReadOnlyShellDoesNotExecuteStartupFilesOrUnsafeSyntax() {
#if !defined(__unix__) && !defined(__APPLE__)
        agent_ctest::skip("Native read-only Bash requires Unix");
#else
        Fixture f;const auto marker=iiFileProvider::fsio::PathInfo(f.work).join("changed.txt"),startup=iiFileProvider::fsio::PathInfo(f.work).join("startup.sh");
        iiFileProvider::native::Device script(false); const auto scriptPathForIO=iiFileProvider::fsio::path(startup);CTEST_CHECK(agent_files::openWrite(script,scriptPathForIO));agent_files::write(script,("echo unsafe > '"+marker+"'\n"));script.close();
        const auto old=agent_ctest::environment("BASH_ENV");
        const bool had=std::getenv("BASH_ENV")!=nullptr;
        CTEST_CHECK(::setenv("BASH_ENV",startup.c_str(),1)==0);
        struct Restore {
            std::string old;
            bool had;
            ~Restore(){if(had)::setenv("BASH_ENV",old.c_str(),1);else ::unsetenv("BASH_ENV");}
        } restore{old,had};
        a::ToolContext context{"child",{},f.work};context.readOnlyShell=true;
        a::ToolRunner runner(f.tools,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        for(int repetition=0;repetition<2;++repetition)
        for(const auto& command:std::vector<std::string>{"pwd","printf '%s\\n' hello | wc -c","cat startup.sh","head -n 1 startup.sh","head -n1 startup.sh","tail -c1 startup.sh","printf '%04d' 7","printf '%s' hello 1>&1","ls -l startup.sh"}) {
            const auto result=runner.run({"safe","Bash",{{"command",command}}},context);
            CTEST_CHECK_MESSAGE(!result.isError,(command+": "+result.text+std::string(ii::json::serialize(result.data))).c_str());
        }
        CTEST_CHECK(!agent_ctest::exists(marker));
        for(int repetition=0;repetition<2;++repetition)
        for(const auto& command:std::vector<std::string>{"echo bad > changed.txt","cat $(touch changed.txt)","printf -v PATH .; cat startup.sh","printf '%10n' PATH; cat startup.sh",
            "head -n 99999999 startup.sh","tail -c99999999 startup.sh","printf '%Q' hello",
            "cat /etc/passwd","ls -R .","find . -delete","git status","cat startup.sh &","PATH=. cat startup.sh"})
            CTEST_CHECK_MESSAGE(runner.run({"unsafe","Bash",{{"command",command}}},context).isError,(command).c_str());
        CTEST_CHECK(!agent_ctest::exists(marker));
#endif
    }
    void aFullChildReadCacheCannotEvictParentObservations() {
        Fixture f;(void)f.memory->directory(f.work);const auto original=iiFileProvider::fsio::PathInfo(f.work).join("original.txt");iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(original);CTEST_CHECK(agent_files::openWrite(file,filePathForIO));agent_files::write(file,"unchanged");file.close();
        for(int i=0;i<256;++i){iiFileProvider::native::Device input(false); const auto inputPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(f.work).join(std::to_string(i)+".txt"));CTEST_CHECK(agent_files::openWrite(input,inputPathForIO));agent_files::write(input,"observation");}
        a::ToolContext parent{"parent",{},f.work};a::ToolRunner runner(f.tools,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        CTEST_CHECK(!runner.run({"parent-read","Read",{{"path",original}}},parent).isError);
        int offset=0;f.model->action=[&](const auto&,const auto&)->a::ModelReply {
            if(offset==256)return {"No durable facts.",{}};std::vector<a::ToolCall> calls;
            for(int n=0;n<64;++n,++offset)calls.push_back({std::to_string(offset),"Read",{{"path",iiFileProvider::fsio::PathInfo(f.work).join(std::to_string(offset)+".txt")}}});
            return {{},calls};
        };
        a::MemoryExtraction extraction(f.memory,f.model,f.policy,f.options);extraction.offer(f.snapshot());CTEST_CHECK(extraction.drain(10000));
        const auto result=f.latest(extraction);CTEST_CHECK_MESSAGE(result["status"]=="completed",ii::json::serialize(result).data());CTEST_COMPARE(result["tool_errors"].int32(),0);
        CTEST_CHECK(!runner.run({"parent-edit","Edit",{{"path",original},{"old_string","unchanged"},{"new_string","parent update"}}},parent).isError);
    }
};
int main(int argc, char** argv)
{
    
    if (argc > 2) { std::cerr << "Expected a case name or --offline" << std::endl; return 1; }
    const std::string_view selection = argc == 2 ? argv[1] : "";
    const bool offline = selection == "--offline";
    agent_ctest::CTestRunner runner(offline ? std::string_view{} : selection);
    MemoryExtractionTests tests;
    runner.run("identicalParentPrefixNativeWriteAndNoForkTranscript", [&] { tests.identicalParentPrefixNativeWriteAndNoForkTranscript(); });
    runner.run("latestPendingCoalescesAndRecalculatesCursor", [&] { tests.latestPendingCoalescesAndRecalculatesCursor(); });
    runner.run("failedAttemptCanRetryAndMissingCursorAfterCompactionUsesVisibleRange", [&] { tests.failedAttemptCanRetryAndMissingCursorAfterCompactionUsesVisibleRange(); });
    runner.run("attemptedDirectMemoryWriteSkipsEvenWhenItsToolResultFailed", [&] { tests.attemptedDirectMemoryWriteSkipsEvenWhenItsToolResultFailed(); });
    runner.run("capabilitiesDenyMcpBeforeValidationAndWritesOutsideOwnedMemory", [&] { tests.capabilitiesDenyMcpBeforeValidationAndWritesOutsideOwnedMemory(); });
    runner.run("cancellationIsIndependentFromParentAndCloseJoins", [&] { tests.cancellationIsIndependentFromParentAndCloseJoins(); });
    runner.run("copiedReadObservationsAreFrozenAndCannotWriteBackToParentCache", [&] { tests.copiedReadObservationsAreFrozenAndCannotWriteBackToParentCache(); });
    runner.run("explicitDenyAskAndHookRewritesCannotExpandMemoryWrites", [&] { tests.explicitDenyAskAndHookRewritesCannotExpandMemoryWrites(); });
    runner.run("boundedTurnsTimeoutCadenceAndContextRetention", [&] { tests.boundedTurnsTimeoutCadenceAndContextRetention(); });
    if (!offline)
        runner.run("nativeReadOnlyShellDoesNotExecuteStartupFilesOrUnsafeSyntax", [&] { tests.nativeReadOnlyShellDoesNotExecuteStartupFilesOrUnsafeSyntax(); });
    runner.run("aFullChildReadCacheCannotEvictParentObservations", [&] { tests.aFullChildReadCacheCannotEvictParentObservations(); });
    return runner.result();
}
