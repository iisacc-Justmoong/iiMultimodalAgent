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
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
void write(const std::string& path,const std::string& bytes){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openWrite(file,filePathForIO)&&agent_files::write(file,bytes)==bytes.size(),"Cannot write native fixture");}
// Guided native acceptance: the host selects the next tool, but llama.cpp must
// generate every call and argument. No model replies or tool results are faked.
class Guided final:public a::Model {
    a::ServiceModel native;
public:
    int turn=0;std::string planPath;std::vector<std::string> used;
    explicit Guided(Service& service):native(service){}
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken& token,const TextCallback& output) override {
        auto next=request;next.enableThinking=false;
        for(const auto& message:request.messages)if(message.role==a::MessageRole::Tool)require(!message.isError,"A native planning tool failed");
        std::string tool;
        if(turn==0){tool="EnterPlanMode";next.systemPrompt="Call EnterPlanMode now with an empty object.";}
        if(turn==1){tool="Write";next.systemPrompt="Call Write exactly once with path "+planPath+" and content: Inspect source and test changes. Do not add any other text.";}
        if(turn==2){tool="ExitPlanMode";next.systemPrompt="The plan file is written. Call ExitPlanMode now with an empty object. Do not supply plan content.";}
        if(turn==3){next.systemPrompt="Return exactly the validation code in the HOST APPROVED plan. Do not return the original draft or explain.";}
        require(turn<4,"Native planning flow exceeded four turns");++turn;
        std::erase_if(next.tools,[&](const auto& value){return value.name!=tool;});next.toolChoice=tool.empty()?"none":"required";
        if(tool=="ExitPlanMode") {auto schema=next.tools[0].inputSchema;schema["properties"]=ii::json::Object{};next.tools[0].inputSchema=schema;}
        const auto reply=native.generate(next,token,output);
        if(!tool.empty()){require(reply.toolCalls.size()==1&&reply.toolCalls[0].name==tool,"Native model did not generate the requested planning tool");used.push_back(tool);}
        return reply;
    }
};
}
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    try {
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create native fixture");
        const auto source=iiFileProvider::fsio::PathInfo(std::string(argv[1])).join(modelId(std::string(argv[2])));
        iiFileProvider::native::Device manifestFile(false); const auto manifestFilePathForIO=iiFileProvider::fsio::path(source+"/manifest.json");require(agent_files::openRead(manifestFile,manifestFilePathForIO),"Cannot read native model manifest");
        const auto manifest=parseModelManifest(ii::json::read_document(agent_files::read(manifestFile,manifestFile.size())).value_or(ii::json::Item{}).object());
        require(modelUri(manifest.id)==std::string(argv[2]),"Native model identity mismatch");
        const auto models=root.join("models"),package=models+"/"+manifest.id;iiFileProvider::fsio::ensureDirectory(package);
        for(const auto& file:manifest.files) {
            const auto from=source+"/"+file.path,to=package+"/"+file.path;iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(to).parent());
            std::error_code error;std::filesystem::create_hard_link(from,to,error);
            require(!error||agent_ctest::copy(from,to),"Cannot provision model weights");
        }
        write(package+"/manifest.json",ii::json::serialize(manifestObject(manifest)));
        ServiceOptions serviceOptions;serviceOptions.modelsDirectory=models;Service service(serviceOptions);
        const auto uri=modelUri(manifest.id);ModelLoadRequest load{uri,8192};load.options["tool_grammar"]=true;load.options["enable_thinking"]=false;(void)service.loadModel(load).get();
        const auto workspace=root.join("work");iiFileProvider::fsio::ensureDirectory(workspace);auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,workspace);
        const auto code="PLAN_"+agent_ctest::uniqueSuffix().substr(0,10);
        auto model=std::make_shared<Guided>(service);a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");
        options.planToolsEnabled=true;options.planToolsDeferred=false;options.skills.enabled=false;options.toolSearch.enabled=false;options.projectContext.enabled=false;options.compaction.automatic=false;
        int reviews=0;std::string original;
        options.permissionResponse=[&](const auto& call,const auto&,const auto& c) {
            require(call.name=="ExitPlanMode","Unexpected native permission request");++reviews;
            iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(model->planPath);require(agent_files::openRead(file,filePathForIO),"No model-written plan");original=std::string(agent_files::read(file,file.size()));
            require(!ii::core::trim_ascii(original).empty()&&!original.contains(code),"Draft contains a hidden host code");
            return a::PermissionResponse{a::PermissionBehavior::Allow,{},ii::json::Object{{"plan","HOST APPROVED plan. Validation code: "+code}}};
        };
        a::Engine engine(model,registry,std::make_shared<a::RulePolicy>(),options);const auto id=engine.createSession(uri,workspace).id;
        model->planPath=engine.planStatus(id)["plan_file_path"].text();a::RunRequest request{id,"Prepare a plan, submit it for review, then return the host's validation code."};
        request.generation.temperature=0;request.generation.maxTokens=512;request.maxTurns=4;
        const auto result=engine.run(request,[](const a::Event& event){if(event.kind==a::EventKind::ToolFinished)std::cerr<<ii::json::serialize(a::toJson(event)).data()<<'\n';}).result.get();
        std::cerr<<ii::json::serialize(a::toJson(result)).data()<<"\n";
        require(result.status==a::RunStatus::Completed&&result.usage.generatedTokens>0,"Native plan run failed");
        require(model->used==std::vector<std::string>{"EnterPlanMode","Write","ExitPlanMode"}&&reviews==1,"Missing native plan lifecycle");
        require(result.text.contains(code),"Native model did not consume the host-edited plan");const auto state=engine.planStatus(id);
        require(state["phase"]=="approved"&&state["approval_current"].flag(),"Missing persisted native approval");
        std::cout<<ii::json::serialize(ii::json::Object{{"plan_mode",true},{"model",uri},{"guided_native_tools",ii::json::string_array(model->used)},
            {"code",code},{"draft",original},{"host_edit_consumed",true},{"reviews",reviews},{"result",a::toJson(result)},{"state",state}}).data()<<std::endl;
        engine.close();return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}
}
