#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool condition,const char* message){if(!condition)throw std::runtime_error(message);}
void write(const std::string& path,const std::string& bytes) {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openWrite(file,filePathForIO)&&agent_files::write(file,bytes)==bytes.size(),"Cannot write native memory fixture");
}
// Tool choice is guided, but every tool argument and recalled answer comes from
// the actual local model. The hidden code is never supplied by this adapter.
class Guided final:public a::Model {
    a::ServiceModel native;
public:
    bool save;int turns=0;ii::json::Array generatedCalls;ii::json::Array memoryInputs;
    Guided(Service& service,bool saving):native(service),save(saving){}
    a::ModelReply generate(const a::ModelRequest& input,const CancellationToken& token,const TextCallback& delta)override {
        auto request=input;request.enableThinking=false;request.generation.temperature=0;
        for(const auto& message:request.messages) {
            if(message.role==a::MessageRole::Tool)require(!message.isError,"Native memory tool failed");
            if(message.metadata.contains("iilocal.project_memory"))memoryInputs.push_back(message.text);
        }
        if(save&&turns<2) {
            const auto name=turns==0?std::string("Read"):std::string("Write");
            std::erase_if(request.tools,[&](const auto& tool){return tool.name!=name;});require(request.tools.size()==1,"Expected native file tool");
            request.toolChoice="required";
            request.systemPrompt=turns==0?"Call Read once to read the user's source file. Use its absolute path exactly as supplied."
                :"Call Write once to save the validation code from the completed Read result into the supplied MEMORY.md path. Include the exact code in the saved text.";
        } else {
            request.tools.clear();request.toolChoice="none";
            request.systemPrompt=save?"The note was saved. Reply with SAVED."
                :"Return only the exact validation code in the provided persistent project memory. If the current context contains no code, return MISSING. Do not invent a code.";
        }
        ++turns;const auto reply=native.generate(request,token,delta);
        for(const auto& call:reply.toolCalls)generatedCalls.push_back(ii::json::Object{{"name",call.name},{"arguments",call.arguments}});
        return reply;
    }
};
}
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    try {
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create memory fixture");
        const auto uri=std::string(argv[2]);const auto source=iiFileProvider::fsio::PathInfo(std::string(argv[1])).join(modelId(uri));
        iiFileProvider::native::Device manifestFile(false); const auto manifestFilePathForIO=iiFileProvider::fsio::path(source+"/manifest.json");require(agent_files::openRead(manifestFile,manifestFilePathForIO),"Cannot open model manifest");
        const auto manifest=parseModelManifest(ii::json::read_document(agent_files::read(manifestFile,manifestFile.size())).value_or(ii::json::Item{}).object());require(modelUri(manifest.id)==uri,"Model identity mismatch");
        const auto models=root.join("models"),package=models+'/'+manifest.id;iiFileProvider::fsio::ensureDirectory(package);
        for(const auto& file:manifest.files) {
            const auto from=source+'/'+file.path,to=package+'/'+file.path;iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(to).parent());
            std::error_code error;std::filesystem::create_hard_link(from,to,error);
            require(!error||agent_ctest::copy(from,to),"Cannot provision native model");
        }
        write(package+"/manifest.json",ii::json::serialize(manifestObject(manifest)));
        ServiceOptions serviceOptions;serviceOptions.modelsDirectory=models;Service service(serviceOptions);
        ModelLoadRequest load{uri,8192};load.options["tool_grammar"]=true;load.options["enable_thinking"]=false;
        (void)service.loadModel(load).get();
        const auto workspace=root.join("work");iiFileProvider::fsio::ensureDirectory(workspace);
        const auto sourceFile=iiFileProvider::fsio::PathInfo(workspace).join("validation.txt");
        const auto code="MEMORY_"+agent_ctest::uniqueSuffix().substr(0,12);
        write(sourceFile,("Validation code: "+code));
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,workspace,{},std::vector<std::string>{root.join("sessions")});
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::AcceptEdits);
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");options.projectMemoryEnabled=true;
        options.projectContext.enabled=false;options.skills.enabled=false;options.compaction.automatic=false;options.toolSearch.enabled=false;
        auto writer=std::make_shared<Guided>(service,true);a::RunResult saved,recalled,control;std::string indexPath;
        {
            a::Engine engine(writer,registry,policy,options);const auto id=engine.createSession(uri,workspace).id;
            indexPath=engine.memory(id)["index_path"].text();
            const auto prompt="Read "+sourceFile+" and remember its validation code by writing a concise note to "+indexPath+". Do not change the code.";
            require(!prompt.contains(code),"Initial prompt must not disclose the code");
            a::RunRequest request{id,prompt};request.maxTurns=3;request.generation.maxTokens=512;request.generation.temperature=0;
            saved=engine.run(request).result.get();
            std::cerr<<ii::json::serialize(ii::json::Object{{"phase","save"},{"result",a::toJson(saved)}}).data()<<std::endl;
            require(saved.status==a::RunStatus::Completed&&saved.usage.generatedTokens>0,"Native memory save failed");
            require(writer->generatedCalls.size()==2&&writer->generatedCalls[0].object()["name"]=="Read"
                &&writer->generatedCalls[1].object()["name"]=="Write","Native model did not read then write memory");
            require(writer->generatedCalls[1].object()["arguments"].object()["content"].text().contains(code),"Native model did not write the observed code");
            require(engine.memory(id)["index"].text().contains(code),"Saved index omitted code");
        }
        // Remove the original source; the second Engine receives a fresh empty
        // transcript and no file tools. It can only learn the code via memory.
        require(agent_ctest::remove(sourceFile),"Cannot remove source before recall");
        auto reader=std::make_shared<Guided>(service,false);
        {
            a::Engine engine(reader,std::make_shared<a::ToolRegistry>(),policy,options);const auto id=engine.createSession(uri,workspace).id;
            require(engine.session(id).messages.empty(),"Recall transcript was not empty");
            a::RunRequest request{id,"What validation code did we save? Return only the code."};request.maxTurns=1;request.generation.maxTokens=128;request.generation.temperature=0;
            recalled=engine.run(request).result.get();
            std::cerr<<ii::json::serialize(ii::json::Object{{"phase","recall"},{"result",a::toJson(recalled)}}).data()<<std::endl;
            require(recalled.status==a::RunStatus::Completed&&ii::core::trim_ascii(recalled.text)==code,"New native session did not recall the exact memory code");
        }
        options.projectMemoryEnabled=false;auto isolated=std::make_shared<Guided>(service,false);
        {
            a::Engine engine(isolated,std::make_shared<a::ToolRegistry>(),policy,options);const auto id=engine.createSession(uri,workspace).id;
            a::RunRequest request{id,"What validation code did we save? Return only the code."};request.maxTurns=1;request.generation.maxTokens=128;request.generation.temperature=0;
            control=engine.run(request).result.get();
            std::cerr<<ii::json::serialize(ii::json::Object{{"phase","disabled"},{"result",a::toJson(control)}}).data()<<std::endl;
            require(control.status==a::RunStatus::Completed&&ii::core::trim_ascii(control.text)=="MISSING"&&isolated->memoryInputs.empty(),"Disabled-memory control leaked or invented the code");
        }
        std::cout<<ii::json::serialize(ii::json::Object{{"passed",true},{"project_memory",true},{"model",uri},{"guided",true},{"code",code},
            {"generated_calls",writer->generatedCalls},{"save",a::toJson(saved)},{"recall",a::toJson(recalled)},
            {"disabled_control",a::toJson(control)},{"source_removed_before_recall",true},{"fresh_empty_recall_session",true}}).data()<<std::endl;
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}
}
