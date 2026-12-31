#include "NativeFixture.h"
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
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
void write(const std::string& path,const std::string& bytes){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openWrite(file,filePathForIO)&&agent_files::write(file,bytes)==bytes.size(),"Cannot write fixture");}
}
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    try {
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create fixture");
        const auto uri=std::string(argv[2]),source=iiFileProvider::fsio::PathInfo(std::string(argv[1])).join(modelId(uri));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(source+"/manifest.json");require(agent_files::openRead(file,filePathForIO),"Cannot read manifest");
        const auto manifest=parseModelManifest(ii::json::read_document(agent_files::read(file,file.size())).value_or(ii::json::Item{}).object());require(modelUri(manifest.id)==uri,"Wrong model identity");
        const auto models=root.join("models"),package=models+'/'+manifest.id;iiFileProvider::fsio::ensureDirectory(package);
        for(const auto& item:manifest.files) {
            const auto target=package+'/'+item.path;iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(target).parent());std::error_code error;
            std::filesystem::create_hard_link((source+'/'+item.path),target,error);
            require(!error||agent_ctest::copy(source+'/'+item.path,target),"Cannot provision model");
        }
        write(package+"/manifest.json",ii::json::serialize(manifestObject(manifest)));
        ServiceOptions serviceOptions;serviceOptions.modelsDirectory=models;Service service(serviceOptions);
        ModelLoadRequest load{uri,8192};load.options["tool_grammar"]=true;load.options["enable_thinking"]=false;(void)service.loadModel(load).get();
        const auto work=root.join("work");iiFileProvider::fsio::ensureDirectory(work);
        const auto marker="LABEL_"+agent_ctest::uniqueSuffix().substr(0,10);
        auto model=std::make_shared<a::ServiceModel>(service);auto tools=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*tools,work);
        auto policy=std::make_shared<a::RulePolicy>();a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");
        options.projectMemoryEnabled=true;options.memoryRecall.enabled=false;options.memoryExtraction.enabled=true;options.memoryExtraction.timeoutMs=180000;
        options.projectContext.enabled=false;options.skills.enabled=false;options.toolSearch.enabled=false;options.compaction.automatic=false;
        a::Engine engine(model,tools,policy,options);const auto id=engine.createSession(uri,work,
            "Respond briefly to conversational requests. In the main conversation, do not use file tools unless the user explicitly asks to inspect or change a file.").id;
        a::RunRequest request{id,"For all my future deployment reports, use "+marker+" as the section heading. This is my standing reporting preference. Please simply acknowledge it."};
        request.maxTurns=4;request.generation.maxTokens=768;request.generation.temperature=0;
        ii::json::Array events;const auto answer=engine.run(request,[&](const a::Event& event){if(event.kind==a::EventKind::MemoryExtraction)events.push_back(event.data);}).result.get();
        std::cerr<<ii::json::serialize(a::toJson(answer)).data()<<std::endl;
        require(answer.status==a::RunStatus::Completed,"Native parent response failed");
        require(engine.drainMemoryExtractions(240000),"Native extraction did not drain");
        const auto state=engine.memoryExtractionStatus(id);std::cerr<<ii::json::serialize(state).data()<<std::endl;
        const auto records=state["records"].array();require(!records.empty(),"No automatic native extraction was admitted");
        const auto extraction=records.back().object();require(extraction["status"]=="completed","Native extraction did not complete");
        require(extraction["usage"].object()["generated_tokens"].int32()>0,"No native extraction usage");
        require(!extraction["saved_topics"].array().empty(),"Native extraction saved no topic");
        bool found=false;for(const auto& value:extraction["saved_topics"].array()) {
            iiFileProvider::native::Device note(false); const auto notePathForIO=iiFileProvider::fsio::path(value.text());require(agent_files::openRead(note,notePathForIO),"Saved topic cannot be read");found|=agent_files::read(note,note.size()).contains(marker);
        }
        require(found,"Extracted topic omitted the reporting preference");
        const auto conversation=engine.session(id);require(conversation.messages.size()==2,"Extraction leaked into main transcript or main wrote memory directly");
        require(engine.extractMemory(id)["status"]=="up_to_date","Completed parent context was extracted twice");
        const auto fresh=engine.createSession(uri,work).id;require(!engine.memory(fresh,marker)["files"].array().empty(),"New session cannot find extracted memory");
        auto disabledOptions=options;disabledOptions.memoryExtraction.enabled=false;disabledOptions.sessionsDirectory=root.join("disabled");
        a::Engine disabled(model,tools,policy,disabledOptions);const auto disabledId=disabled.createSession(uri,work).id;
        a::RunRequest control{disabledId,"Please acknowledge that I prefer concise reports."};control.generation.maxTokens=128;control.generation.temperature=0;
        require(disabled.run(control).result.get().status==a::RunStatus::Completed,"Disabled control failed");
        require(disabled.memoryExtractionStatus(disabledId)["records"].array().empty(),"Disabled extraction ran");
        std::cout<<ii::json::serialize(ii::json::Object{{"passed",true},{"model",uri},{"marker",marker},{"model_requests_unmodified",true},
            {"answer",a::toJson(answer)},{"events",events},{"extraction",extraction},{"new_session_memory",true},{"disabled_control",true}}).data()<<std::endl;
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}
}
