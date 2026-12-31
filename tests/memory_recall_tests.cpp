#include <algorithm>
#include <format>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <memory>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/MemoryRecall.h>
#include "CTestSupport.h"
#include <atomic>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void put(const std::string& path,const std::string& bytes) {iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent());iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(f,fPathForIO)||agent_files::write(f,bytes)!=bytes.size())throw std::runtime_error("fixture write");}
class Model final:public a::Model {
public:
    std::function<a::ModelReply(const a::ModelRequest&,const CancellationToken&)> reply;
    int calls=0;a::ModelRequest request;
    a::ModelReply generate(const a::ModelRequest& value,const CancellationToken& token,const std::function<bool(const std::string&)>&)override {
        ++calls;request=value;return reply?reply(value,token):a::ModelReply{"{\"selected_memories\":[\"selected.md\"]}",{},Usage{11,7}};
    }
};
struct Fixture {
    agent_ctest::Workspace root;std::string work=root.join("work");
    std::shared_ptr<a::ProjectMemory> memory;std::shared_ptr<Model> model=std::make_shared<Model>();
    Fixture() {iiFileProvider::fsio::ensureDirectory(work);a::ProjectMemoryOptions o;o.directory=root.join("state");memory=std::make_shared<a::ProjectMemory>(o);memory->directory(work);}
    std::string topic(const std::string& name,const std::string& body) {auto path=iiFileProvider::fsio::PathInfo(memory->directory(work)).join(name);put(path,body);return path;}
    a::ToolContext context() {return {"session","run",work,root.join("artifacts"),{}};}
};
}
class MemoryRecallTests final {
public:
    void rankerSeesMetadataAndFiltersInventedPaths() {
        Fixture f;const auto one=f.topic("selected.md","---\nname: Build\ndescription: Packaging constraints\ntype: project\n---\nSECRET_TOPIC_BODY_748");
        f.topic("second.md","---\ndescription: Release checklist\n---\nOther content");f.topic("MEMORY.md","INDEX_IGNORED");
        f.topic("nested/MEMORY.md","---\ndescription: NESTED_INDEX_IGNORED\n---\nIndex");
        f.model->reply=[](const auto&,const auto&)->a::ModelReply{return {"{\"selected_memories\":[\"selected.md\",\"selected.md\",\"../escape.md\",\"MEMORY.md\",\"second.md\"]}",{},Usage{11,7}};};
        a::MemoryRecall recall(f.memory,f.model);auto result=recall.select(f.work,"fixture","Prepare the release package");
        CTEST_COMPARE(result["status"].text(),"completed");CTEST_COMPARE(result["selected"].array().size(),2);
        const auto request=ii::json::serialize(a::toJson(f.model->request.messages.front()));
        CTEST_CHECK(request.contains("Packaging constraints"));CTEST_CHECK(!request.contains("SECRET_TOPIC_BODY_748"));CTEST_CHECK(!request.contains("INDEX_IGNORED"));
        CTEST_CHECK(f.model->request.tools.empty());CTEST_CHECK(f.model->request.systemPromptOnly);CTEST_COMPARE(f.model->request.toolChoice,"none");
        const auto paths=f.model->request.responseSchema["properties"].object()["selected_memories"].object()["items"].object()["enum"].array();
        CTEST_COMPARE(paths.size(),2);CTEST_CHECK(std::ranges::contains(paths, "second.md"));CTEST_CHECK(std::ranges::contains(paths, "selected.md"));
        CTEST_COMPARE(result["selected"].array().front().object()["absolute_path"].text(),one);
        auto attached=recall.attach(result,f.context());CTEST_COMPARE(attached.size(),2);CTEST_CHECK(attached.front().text.contains("SECRET_TOPIC_BODY_748"));
        CTEST_COMPARE(attached.front().role,a::MessageRole::User);CTEST_CHECK(attached.front().metadata.contains("iilocal.memory_recall"));
    }
    void candidateEnumCountsTowardTheInputBudget() {
        Fixture f;
        for(int i=0;i<20;++i)f.topic(std::format("topic-{:02}.md",i),
            "---\ndescription: A deployment reference with release and packaging instructions\n---\nBody");
        a::MemoryRecallOptions options;options.maxInputBytes=1600;
        f.model->reply=[](const auto&,const auto&)->a::ModelReply{return {"{\"selected_memories\":[]}",{}};};
        a::MemoryRecall recall(f.memory,f.model,options);auto result=recall.select(f.work,"fixture","Prepare the release");
        CTEST_COMPARE(result["status"].text(),"completed");CTEST_CHECK(result["candidate_count"].int32()>0);CTEST_CHECK(result["candidate_count"].int32()<20);
        const auto payload=ii::json::read_document(f.model->request.messages.front().text).value_or(ii::json::Item{}).object();ii::json::Array paths;
        for(const auto& value:payload["memories"].array())paths.push_back(value.object()["path"]);
        CTEST_COMPARE(f.model->request.responseSchema["properties"].object()["selected_memories"].object()["items"].object()["enum"].array(),paths);
        const ii::json::Object input{{"system",f.model->request.systemPrompt},{"input",payload},{"schema",f.model->request.responseSchema}};
        CTEST_CHECK(ii::json::serialize(input).size()<=options.maxInputBytes);
        CTEST_CHECK(!result["diagnostics"].array().empty());
    }
    void boundedSurfacingRecordsOnlyCompleteReadsAsEditable() {
        Fixture f;const auto path=f.topic("selected.md",agent_ctest::repeat("가",2000));
        a::MemoryRecallOptions options;options.maxFileBytes=257;a::MemoryRecall recall(f.memory,f.model,options);
        auto result=recall.select(f.work,"fixture","Recall project details");auto context=f.context();
        auto messages=recall.attach(result,context);CTEST_COMPARE(messages.size(),1);
        const auto metadata=messages.front().metadata["iilocal.memory_recall"].object();CTEST_CHECK(metadata["truncated"].flag());
        CTEST_COMPARE(metadata["content_bytes"].int32(),255);CTEST_CHECK(!messages.front().text.contains("\xef\xbf\xbd"));
        CTEST_CHECK(messages.front().text.contains("Excerpt truncated: true"));
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,f.work);f.memory->bindWorkspaceTools(*registry);
        a::ToolRunner runner(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::AcceptEdits));
        CTEST_CHECK(runner.run({"edit","Edit",{{"path",path},{"old_string",agent_ctest::repeat("가",1)},{"new_string","x"},{"replace_all",true}}},context).isError);
        put(path,"Complete old note");result=recall.select(f.work,"fixture","Recall project details");messages=recall.attach(result,context);CTEST_COMPARE(messages.size(),1);
        CTEST_CHECK(!runner.run({"edit2","Edit",{{"path",path},{"old_string","old"},{"new_string","new"}}},context).isError);
    }
    void staleSelectionAndFailedRankerDoNotInject() {
        Fixture f;const auto path=f.topic("selected.md","---\ndescription: Useful\n---\nOriginal");a::MemoryRecall recall(f.memory,f.model);
        auto result=recall.select(f.work,"fixture","Recall project context");put(path,"Changed during ranking");
        CTEST_CHECK(recall.attach(result,f.context()).empty());CTEST_CHECK(!result["diagnostics"].array().empty());
        f.model->reply=[](const auto&,const auto&)->a::ModelReply{return {"not json",{}};};
        CTEST_COMPARE(recall.select(f.work,"fixture","Recall context")["status"].text(),"failed");
        f.model->reply=[](const auto&,const auto& token)->a::ModelReply {while(!token.isCancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));token.throwIfCancelled();return {};};
        a::MemoryRecallOptions options;options.timeoutMs=20;a::MemoryRecall timed(f.memory,f.model,options);
        CTEST_COMPARE(timed.select(f.work,"fixture","Recall context")["status"].text(),"timeout");
        CancellationToken cancelled;cancelled.cancel();CTEST_COMPARE(timed.select(f.work,"fixture","Recall context",{},cancelled)["status"].text(),"cancelled");
    }
    void deduplicationAndContextCapFollowVisibleMessages() {
        Fixture f;const auto path=f.topic("selected.md","Small note");a::MemoryRecall recall(f.memory,f.model);
        auto first=recall.select(f.work,"fixture","Recall useful context");auto messages=recall.attach(first,f.context());CTEST_COMPARE(messages.size(),1);
        const auto calls=f.model->calls;auto duplicate=recall.select(f.work,"fixture","Recall useful context",messages);
        CTEST_COMPARE(f.model->calls,calls);CTEST_CHECK(duplicate["selected"].array().empty());
        auto context=f.context();a::Message tool{{},a::MessageRole::Tool,"Read",{},"read",false,{{"path",path},{"sha256",first["selected"].array().front().object()["sha256"]},{"complete",true}}};
        CTEST_CHECK(recall.attach(first,context,{tool}).empty());
        a::MemoryRecallOptions options;options.maxContextBytes=1;a::MemoryRecall capped(f.memory,f.model,options);
        auto none=capped.select(f.work,"fixture","Recall useful context");CTEST_CHECK(capped.attach(none,context).empty());
        options.enabled=false;a::MemoryRecall disabled(f.memory,f.model,options);
        CTEST_COMPARE(disabled.select(f.work,"fixture","Recall context")["status"].text(),"disabled");
    }
    void successfulToolsExcludeErrorsAndOldConversationTurns() {
        std::vector<a::Message> messages{{"old",a::MessageRole::User,"Previous question"},
            {"a",a::MessageRole::Assistant,{},{{"r","Read",{}},{"w","Write",{}}}},
            {"tr",a::MessageRole::Tool,"ok",{},"r"},{"tw",a::MessageRole::Tool,"ok",{},"w"},
            {"now",a::MessageRole::User,"Current question"},{"b",a::MessageRole::Assistant,{},{{"r2","Read",{}}}},
            {"tr2",a::MessageRole::Tool,"failed",{},"r2",true}};
        CTEST_COMPARE(a::MemoryRecall::recentSuccessfulTools(messages),std::vector<std::string>{"Write"});
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    MemoryRecallTests tests;
    runner.run("rankerSeesMetadataAndFiltersInventedPaths", [&] { tests.rankerSeesMetadataAndFiltersInventedPaths(); });
    runner.run("candidateEnumCountsTowardTheInputBudget", [&] { tests.candidateEnumCountsTowardTheInputBudget(); });
    runner.run("boundedSurfacingRecordsOnlyCompleteReadsAsEditable", [&] { tests.boundedSurfacingRecordsOnlyCompleteReadsAsEditable(); });
    runner.run("staleSelectionAndFailedRankerDoNotInject", [&] { tests.staleSelectionAndFailedRankerDoNotInject(); });
    runner.run("deduplicationAndContextCapFollowVisibleMessages", [&] { tests.deduplicationAndContextCapFollowVisibleMessages(); });
    runner.run("successfulToolsExcludeErrorsAndOldConversationTurns", [&] { tests.successfulToolsExcludeErrorsAndOldConversationTurns(); });
    return runner.result();
}
