#include "NativeFixture.h"
#include <algorithm>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <filesystem>
#include <iostream>
#include <mutex>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
void write(const std::string& path,const std::string& bytes){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openWrite(file,filePathForIO)&&agent_files::write(file,bytes)==bytes.size(),"Cannot write fixture");}
std::string read(const std::string& path){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openRead(file,filePathForIO),"Cannot read fixture");return agent_files::read(file,file.size());}
}
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    try {
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create fixture");
        const auto uri=std::string(argv[2]),source=iiFileProvider::fsio::PathInfo(std::string(argv[1])).join(modelId(uri));
        const auto manifest=parseModelManifest(ii::json::read_document(read(source+"/manifest.json")).value_or(ii::json::Item{}).object());require(modelUri(manifest.id)==uri,"Wrong model identity");
        const auto models=root.join("models"),package=models+'/'+manifest.id;iiFileProvider::fsio::ensureDirectory(package);
        for(const auto& item:manifest.files) {
            const auto target=package+'/'+item.path;iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(target).parent());std::error_code error;
            std::filesystem::create_hard_link((source+'/'+item.path),target,error);
            require(!error||agent_ctest::copy(source+'/'+item.path,target),"Cannot provision model");
        }
        write(package+"/manifest.json",ii::json::serialize(manifestObject(manifest)));
        ServiceOptions serviceOptions;serviceOptions.modelsDirectory=models;Service service(serviceOptions);
        ModelLoadRequest load{uri,8192};load.options["tool_grammar"]=true;load.options["enable_thinking"]=false;(void)service.loadModel(load).get();
        const auto work=root.join("work"),sessions=root.join("sessions");iiFileProvider::fsio::ensureDirectory(work);a::SessionStore store(sessions);
        for(int i=0;i<5;++i){const auto id=store.create(uri,"Prior conversation",work).id;store.acquire(id)->append({{},a::MessageRole::User,"We discussed report language preferences in this project."});}
        auto model=std::make_shared<a::ServiceModel>(service);auto tools=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*tools,work);
        auto policy=std::make_shared<a::RulePolicy>();a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=sessions;
        options.projectMemoryEnabled=true;options.sessionHistoryEnabled=true;options.memoryRecall.enabled=false;options.memoryExtraction.enabled=false;
        options.memoryDream.automatic=true;options.projectContext.enabled=false;options.skills.enabled=false;options.toolSearch.enabled=false;options.compaction.automatic=false;
        ii::json::Array calls;std::mutex callsMutex;
        options.hooks.push_back([&](const a::HookInput& input,const auto&) {
            if(input.kind==a::HookKind::AfterTool){std::lock_guard lock(callsMutex);ii::json::Object call{{"session_id",input.sessionId},
                {"name",input.call.name},{"arguments",input.call.arguments},{"is_error",input.result.isError},{"result",input.result.text}};
                calls.push_back(call);std::cerr<<ii::json::serialize(call).data()<<std::endl;}return a::HookResult{};
        });
        a::Engine engine(model,tools,policy,options);const auto id=engine.createSession(uri,work,
            "For a conversational acknowledgement, output ACK only and do not use tools. When a separate memory maintenance instruction is appended, execute that maintenance using its permitted native tools.").id;
        const auto memory=engine.memory(id);const auto directory=memory["directory"].text(),index=memory["index_path"].text();
        const auto topic=iiFileProvider::fsio::PathInfo(directory).join("preferences.md");
        const std::string old="---\nname: Report preferences\ndescription: Standing language and heading preferences for reports\ntype: feedback\n---\nReports must use English only.\n";
        write(topic,old);write(index,"# Project memory\n- [Report preferences](preferences.md)\n- [Duplicate report preferences](preferences.md)\n");
        const auto marker="REPORT_"+agent_ctest::uniqueSuffix().substr(0,10);
        a::RunRequest request{id,"My permanent reporting preference has changed: use Korean, and use "+marker+" as the section heading in every future report. This supersedes my previous English-only reporting preference. Please simply acknowledge it."};
        request.maxTurns=4;request.generation.maxTokens=1536;request.generation.temperature=0;
        ii::json::Array events;const auto answer=engine.run(request,[&](const a::Event& event){if(event.kind==a::EventKind::MemoryDream)events.push_back(event.data);}).result.get();
        std::cerr<<ii::json::serialize(a::toJson(answer)).data()<<std::endl;
        require(answer.status==a::RunStatus::Completed,"Native parent response failed");require(engine.drainMemoryDreams(360000),"Native dream did not drain");
        const auto state=engine.memoryDreamStatus(id);std::cerr<<ii::json::serialize(state).data()<<std::endl;
        const auto records=state["records"].array();require(!records.empty(),"Automatic native dream was not admitted");const auto dream=records.back().object();
        require(dream["status"]=="completed"&&dream["tool_errors"].int32()==0,"Native dream did not complete cleanly");
        require(dream["usage"].object()["generated_tokens"].int32()>0&&dream["last_consolidated_ms"].integer()>0,"No native dream usage or successful timestamp");
        require(dream["sessions_reviewing"].int32()==5,"Default prior-session gate did not apply");
        const auto consolidated=read(topic),pruned=read(index);
        require(consolidated!=old&&consolidated.contains(marker)&&!consolidated.contains("Reports must use English only."),"Native dream did not replace the obsolete preference");
        require(agent_ctest::occurrences(pruned,"preferences.md")==1&&std::ranges::count(pruned,'\n')<=200&&pruned.size()<=25000,"Native dream did not deduplicate the memory index");
        require(engine.session(id).messages.size()==2&&engine.queuedInputs(id)["count"].int32()==0,"Dream polluted main conversation");
        require(std::ranges::contains(dream["written_paths"].array(), topic)&&std::ranges::contains(dream["written_paths"].array(), index),"Missing successful native file changes");
        const auto next=engine.createSession(uri,work).id;require(!engine.memory(next,marker)["files"].array().empty(),"New session cannot find consolidated preference");
        std::cout<<ii::json::serialize(ii::json::Object{{"passed",true},{"model",uri},{"marker",marker},{"model_requests_unmodified",true},
            {"answer",a::toJson(answer)},{"events",events},{"dream",dream},{"calls",calls},{"consolidated_topic",std::string(consolidated)},
            {"pruned_index",std::string(pruned)},{"new_session_memory",true},{"main_message_count",2}}).data()<<std::endl;
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}
}
