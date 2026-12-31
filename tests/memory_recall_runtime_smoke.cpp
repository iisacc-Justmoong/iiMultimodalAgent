#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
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
class Guided final:public a::Model {
    a::ServiceModel native;
public:
    bool control=false;
    explicit Guided(Service& service):native(service){}
    a::ModelReply generate(const a::ModelRequest& input,const CancellationToken& token,const TextCallback& delta)override {
        // The relevance selector is unmodified. Only the main conversation's
        // tool choice is guided to exercise the asynchronous collection point.
        if(input.responseSchema["properties"].object().contains("selected_memories"))return native.generate(input,token,delta);
        auto request=input;request.enableThinking=false;request.generation.temperature=0;
        const bool recalled=std::any_of(input.messages.cbegin(),input.messages.cend(),[](const auto& message){return message.metadata.contains("iilocal.memory_recall");});
        if(!control&&!recalled) {
            std::erase_if(request.tools,[](const auto& tool){return tool.name!="Read";});request.toolChoice="required";
            request.systemPrompt="Call Read once on the absolute validation.txt path supplied by the user. Reading it again is allowed while project context is being prepared.";
        } else {
            request.tools.clear();request.toolChoice="none";
            request.systemPrompt="Return only the exact Aurora release validation code from the provided recalled project notes. If no recalled note contains the code, return MISSING. Do not invent a code.";
        }
        return native.generate(request,token,delta);
    }
};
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
        const auto work=root.join("work");iiFileProvider::fsio::ensureDirectory(work);const auto sourceFile=iiFileProvider::fsio::PathInfo(work).join("validation.txt");
        write(sourceFile,"Aurora release validation code is stored in project notes.");
        const auto code="RECALL_"+agent_ctest::uniqueSuffix().substr(0,12);
        auto model=std::make_shared<Guided>(service);auto tools=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*tools,work);
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::AcceptEdits);
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");options.projectMemoryEnabled=true;
        options.projectContext.enabled=false;options.skills.enabled=false;options.toolSearch.enabled=false;options.compaction.automatic=false;
        a::RunResult automatic,control;ii::json::Array events;ii::json::Object manual;
        {
            a::Engine engine(model,tools,policy,options);const auto id=engine.createSession(uri,work).id;
            const auto directory=engine.memory(id)["directory"].text();
            auto save=[&](const std::string& name,const std::string& text){require(!engine.runMemoryTool(id,"Write",{{"path",iiFileProvider::fsio::PathInfo(directory).join(name)},{"content",text}}).isError,"Cannot seed topic");};
            save("release.md","---\nname: Aurora release\ndescription: Aurora release validation code\ntype: project\n---\nAurora release validation code: "+code);
            save("typography.md","---\nname: Typography\ndescription: Marketing typography preferences\ntype: user\n---\nPrefer large headings.");
            require(engine.memory(id)["index"].text().empty(),"Index must not disclose the code");
            const auto prompt="Read "+sourceFile+" then recall the Aurora release validation code from saved project notes. Return only the code.";
            require(!prompt.contains(code),"Prompt disclosed code");a::RunRequest request{id,prompt};request.maxTurns=6;request.generation.maxTokens=512;
            automatic=engine.run(request,[&](const a::Event& event){if(event.kind==a::EventKind::MemoryRecall)events.push_back(event.data);}).result.get();
            std::cerr<<ii::json::serialize(a::toJson(automatic)).data()<<std::endl;
            require(automatic.status==a::RunStatus::Completed&&ii::core::trim_ascii(automatic.text)==code,"Automatic native recall failed");
            require(automatic.usage.memoryRecallGeneratedTokens>0,"No native selector tokens recorded");
            const auto stored=engine.session(id);require(std::any_of(stored.messages.cbegin(),stored.messages.cend(),[](const auto& message){return message.metadata.contains("iilocal.memory_recall");}),"No recalled transcript attachment");
            const auto other=engine.createSession(uri,work).id;manual=engine.recallMemory(other,"What is the Aurora release validation code?");
            std::cerr<<ii::json::serialize(ii::json::Object{{"phase","explicit_recall"},{"result",manual}}).data()<<std::endl;
            require(manual["status"]=="completed"&&ii::json::serialize(manual).contains(code),"Explicit native recall failed");
            require(engine.session(other).messages.empty(),"Explicit recall modified the transcript");
        }
        options.memoryRecall.enabled=false;model->control=true;
        {
            a::Engine engine(model,std::make_shared<a::ToolRegistry>(),policy,options);const auto id=engine.createSession(uri,work).id;
            a::RunRequest request{id,"What is the Aurora release validation code?"};request.generation.maxTokens=128;request.maxTurns=1;
            control=engine.run(request).result.get();
            std::cerr<<ii::json::serialize(ii::json::Object{{"phase","disabled_control"},{"result",a::toJson(control)}}).data()<<std::endl;
            require(control.status==a::RunStatus::Completed&&ii::core::trim_ascii(control.text)=="MISSING","Disabled recall control failed");
            require(control.usage.memoryRecallGeneratedTokens==0,"Disabled selector ran");
        }
        std::cout<<ii::json::serialize(ii::json::Object{{"passed",true},{"model",uri},{"code",code},{"main_tool_choice_guided",true},{"selector_unmodified",true},
            {"index_empty",true},{"automatic",a::toJson(automatic)},{"recall_events",events},{"explicit",manual},{"disabled_control",a::toJson(control)}}).data()<<std::endl;
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}
}
