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
        const auto sessions=root.join("sessions");a::SessionStore store(sessions);
        const auto old=store.create(uri,"Old conversation",work).id;
        {
            auto lease=store.acquire(old);
            for(int i=0;i<8;++i)lease->append({{},a::MessageRole::User,"Build log "+std::to_string(i)+": "+std::string(160000,'x')});
            lease->append({{},a::MessageRole::User,"The release alias is "+marker+". Keep this exact spelling."});
        }
        auto model=std::make_shared<a::ServiceModel>(service);auto tools=std::make_shared<a::ToolRegistry>();
        auto policy=std::make_shared<a::RulePolicy>();a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=sessions;options.sessionHistoryEnabled=true;
        options.projectContext.enabled=false;options.skills.enabled=false;options.toolSearch.enabled=false;options.compaction.automatic=false;
        a::Engine engine(model,tools,policy,options);const auto id=engine.createSession(uri,work).id;
        a::RunRequest request{id,"Find the release alias in our previous conversations. Use SessionSearch with the literal query release alias. Reply with the exact alias from the matching message."};
        request.maxTurns=5;request.generation.maxTokens=768;request.generation.temperature=0;
        const auto answer=engine.run(request).result.get();require(answer.status==a::RunStatus::Completed,"Native history run did not complete");
        require(answer.text.contains(marker),"Native answer omitted the saved alias");
        bool observed=false;ii::json::Array calls;int errors=0;
        for(const auto& message:engine.session(id).messages) {
            for(const auto& call:message.toolCalls){calls.push_back(ii::json::Object{{"name",call.name},{"arguments",call.arguments}});require(call.name=="SessionSearch","Unexpected tool");}
            if(message.role!=a::MessageRole::Tool)continue;errors+=message.isError;
            for(const auto& value:message.data["matches"].array()) {
                const auto hit=value.object();observed|=hit["session_id"]==old&&hit["snippet"].text().contains(marker)&&hit["byte_offset"].integer()>1024*1024;
            }
        }
        require(observed&&!errors,"Native search did not retrieve the owned large transcript tail");
        auto disabledOptions=options;disabledOptions.sessionHistoryEnabled=false;
        a::Engine disabled(model,tools,policy,disabledOptions);require(!disabled.sessionSearchTool(),"Disabled history remains advertised");
        std::cout<<ii::json::serialize(ii::json::Object{{"passed",true},{"model",uri},{"marker",marker},{"model_requests_unmodified",true},
            {"answer",a::toJson(answer)},{"calls",calls},{"tool_errors",errors},{"large_history_tail_found",observed},{"disabled_control",true}}).data()<<std::endl;
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}
}
