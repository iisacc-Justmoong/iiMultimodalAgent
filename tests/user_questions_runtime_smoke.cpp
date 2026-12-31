#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <memory>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/PermissionRequests.h>
#include <iiMultimodalAgent/agent/McpTools.h>
#include <iiMultimodalAgent/mcp/LocalApplications.h>
#include <iiMultimodalAgent/mcp/HttpClient.h>
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
void write(const std::string& path,const std::string& bytes){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openWrite(file,filePathForIO)&&agent_files::write(file,bytes)==bytes.size(),"Cannot write native fixture");}
// The host selects the question tool, while the native model generates the
// question/choices and then consumes the answer received through the broker.
class Guided final:public a::Model {
    a::ServiceModel native;
    std::string toolName;
public:
    int turn=0;ii::json::Object asked;
    explicit Guided(Service& service,std::string name="AskUserQuestion"):native(service),toolName(std::move(name)){}
    a::ModelReply generate(const a::ModelRequest& request,const CancellationToken& token,const TextCallback& output) override {
        auto next=request;next.enableThinking=false;
        for(const auto& message:request.messages)if(message.role==a::MessageRole::Tool)require(!message.isError,"A native question tool failed");
        require(turn<2,"Native question flow exceeded two turns");
        if(turn++==0) {
            next.systemPrompt="Call "+toolName+" once. Ask for the validation code. Use header Code and two choices: Provide, Skip. Do not answer the question yourself.";
            std::erase_if(next.tools,[&](const auto& value){return value.name!=toolName;});next.toolChoice="required";
            auto schema=next.tools[0].inputSchema;auto properties=schema["properties"].object();
            properties.erase("answers");properties.erase("annotations");schema["properties"]=properties;next.tools[0].inputSchema=schema;
        } else {
            next.tools.clear();next.toolChoice="none";
            next.systemPrompt="Return exactly the validation code supplied in the user question response. Do not explain or add text.";
        }
        const auto reply=native.generate(next,token,output);
        if(turn==1){require(reply.toolCalls.size()==1&&reply.toolCalls[0].name==toolName,"Native model did not generate the requested question");asked=reply.toolCalls[0].arguments;}
        return reply;
    }
};
}
int main(int argc,char** argv) {
    if(argc!=3&&argc!=5)return 2;
    const bool appUi=argc==5;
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
        const auto code="ANSWER_"+agent_ctest::uniqueSuffix().substr(0,10);
        std::string toolName="AskUserQuestion";std::shared_ptr<mcp::HttpClient> appClient;
        if(appUi) {
            const auto discovered=mcp::discoverLocalApplications(std::string(argv[3]));
            const auto appId=std::string(argv[4]);
            std::vector<mcp::LocalApplicationEndpoint> matches;for(const auto& endpoint:discovered.applications)if(endpoint.application.id==appId)matches.push_back(endpoint);
            require(matches.size()==1,"Expected exactly one isolated app instance");
            mcp::HttpOptions transport;transport.endpoint=matches[0].endpoint;transport.requestTimeoutMs=120000;
            transport.bearerToken=[token=matches[0].bearerToken]{return token;};appClient=std::make_shared<mcp::HttpClient>(transport);
            toolName="mcp__app__AskUserQuestion";bool found=false;
            for(auto tool:a::mcpTools(appClient,{"app",appId}))if(tool.definition.name==toolName){registry->add(std::move(tool));found=true;}
            require(found,"App did not advertise its question tool");
            std::cout<<ii::json::serialize(ii::json::Object{{"question_ui_ready",true},{"app_id",appId},{"code",code}}).data()<<std::endl;
        }
        auto model=std::make_shared<Guided>(service,toolName);a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");
        options.userQuestionsEnabled=!appUi;options.userQuestions.deferred=false;options.skills.enabled=false;options.toolSearch.enabled=false;options.projectContext.enabled=false;options.compaction.automatic=false;
        options.permissionRequests=std::make_shared<a::PermissionRequests>();int reviews=0;
        a::Engine engine(model,registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),options);
        const auto id=engine.createSession(uri,workspace).id;a::RunRequest request{id,"Ask me for a validation code, then return my answer."};
        request.generation.temperature=0;request.generation.maxTokens=512;request.maxTurns=2;
        const auto result=engine.run(request,[&](const a::Event& event) {
            if(!appUi&&event.kind==a::EventKind::PermissionRequested) {
                ++reviews;auto input=event.data["request"].object()["input"].object();
                require(!ii::json::serialize(input).contains(code),"Question contained a hidden answer");
                ii::json::Object answers;for(const auto& q:input["questions"].array())answers[q.object()["question"].text()]=code;
                require(!answers.empty(),"Permission request omitted native questions");input["answers"]=answers;
                const auto accepted=options.permissionRequests->respond(event.data["request_id"].text(),{{"behavior","allow"},{"updatedInput",input}});
                require(accepted["accepted"].flag(),"Host answer was not accepted");
            }
            if(event.kind==a::EventKind::ToolFinished)std::cerr<<ii::json::serialize(a::toJson(event)).data()<<'\n';
        }).result.get();
        std::cerr<<ii::json::serialize(a::toJson(result)).data()<<"\n";
        require(result.status==a::RunStatus::Completed&&result.usage.generatedTokens>0&&reviews==(appUi?0:1),"Native question run failed");
        require(!ii::json::serialize(model->asked).contains(code),"Question contained the hidden code");
        require(ii::core::trim_ascii(result.text)==code,"Native model did not consume the host answer exactly");
        std::cout<<ii::json::serialize(ii::json::Object{{"user_questions",true},{"app_ui",appUi},{"model",uri},{"guided_native_tools",ii::json::Array{toolName}},
            {"code",code},{"question",model->asked},{"host_answer_consumed",true},{"reviews",reviews},{"result",a::toJson(result)}}).data()<<std::endl;
        engine.close();return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}
}
