#include "NativeFixture.h"
#include <format>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include "../third_party/cpp-httplib/httplib.h"
#include <atomic>
#include <filesystem>
#include <iostream>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
std::string read(const std::string& path){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openRead(file,filePathForIO),"Cannot read model manifest");return agent_files::read(file,file.size());}
struct Endpoint {
    httplib::Server server;std::thread worker;int port;std::atomic<int> calls=0;
    Endpoint(std::string marker){server.Get("/document",[this,marker](const auto& request,auto& response){++calls;
        require(!request.has_header("Cookie")&&!request.has_header("Authorization"),"Unexpected web authentication");
        response.set_content(("<html><head><title>Fixture</title><script>IGNORED</script></head><body><h1>Deployment record</h1><p>"
            "The current deployment verification code is <strong>"+marker+"</strong>. This is the only verification code on this page.</p></body></html>"),"text/html; charset=utf-8");});
        port=server.bind_to_any_port("127.0.0.1");require(port>0,"Cannot bind native web fixture");worker=std::thread([this]{server.listen_after_bind();});server.wait_until_ready();}
    ~Endpoint(){server.stop();worker.join();}
    std::string origin()const{return std::format("http://127.0.0.1:{}",port);}
};
}
int main(int argc,char** argv){if(argc!=3)return 2;
    try {
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create native fixture");
        const auto uri=std::string(argv[2]),source=iiFileProvider::fsio::PathInfo(std::string(argv[1])).join(modelId(uri));
        const auto manifest=parseModelManifest(ii::json::read_document(read(source+"/manifest.json")).value_or(ii::json::Item{}).object());require(modelUri(manifest.id)==uri,"Model mismatch");
        const auto models=root.join("models"),package=models+'/'+manifest.id;iiFileProvider::fsio::ensureDirectory(package);
        for(const auto& item:manifest.files){const auto target=package+'/'+item.path;iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(target).parent());std::error_code error;
            std::filesystem::create_hard_link((source+'/'+item.path),target,error);require(!error||agent_ctest::copy(source+'/'+item.path,target),"Cannot provision model");}
        iiFileProvider::native::Device manifestFile(false); const auto manifestFilePathForIO=iiFileProvider::fsio::path(package+"/manifest.json");require(agent_files::openWrite(manifestFile,manifestFilePathForIO),"Cannot write manifest");agent_files::write(manifestFile,ii::json::serialize(manifestObject(manifest)));manifestFile.close();
        ServiceOptions so;so.modelsDirectory=models;Service service(so);ModelLoadRequest load{uri,8192};load.options={{"tool_grammar",true},{"enable_thinking",false}};(void)service.loadModel(load).get();
        const auto marker="WEB_"+agent_ctest::uniqueSuffix().substr(0,12);Endpoint endpoint(marker);
        const auto work=root.join("work");iiFileProvider::fsio::ensureDirectory(work);auto model=std::make_shared<a::ServiceModel>(service);auto registry=std::make_shared<a::ToolRegistry>();
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Default,std::vector<a::PermissionRule>{{"WebFetch(domain:127.0.0.1)",a::PermissionBehavior::Allow}});
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");options.webFetchEnabled=true;options.webFetch.deferred=false;
        options.webFetch.privateOrigins={endpoint.origin()};options.webFetch.maxTokens=512;options.webFetch.summaryTimeoutMs=120000;
        options.skills.enabled=false;options.projectContext.enabled=false;options.compaction.automatic=false;options.toolSearch.enabled=false;
        ii::json::Array tools;options.hooks.push_back([&](const a::HookInput& input,const auto&){if(input.kind==a::HookKind::AfterTool){
            ii::json::Object item{{"name",input.call.name},{"arguments",input.call.arguments},{"result",input.result.data},{"is_error",input.result.isError}};tools.push_back(item);
            std::cerr<<ii::json::serialize(item).data()<<std::endl;}return a::HookResult{};});
        a::Engine engine(model,registry,policy,options);const auto id=engine.createSession(uri,work,"Use WebFetch to read a requested page. After its result, answer with the exact verification code only. Do not guess codes.").id;
        a::RunRequest request{id,"Open "+endpoint.origin()+"/document with WebFetch. Extract the deployment verification code and answer with that code only."};request.maxTurns=4;request.generation.maxTokens=512;request.generation.temperature=0;
        const auto answer=engine.run(request).result.get();std::cerr<<ii::json::serialize(a::toJson(answer)).data()<<std::endl;
        require(answer.status==a::RunStatus::Completed&&answer.text.contains(marker),"Native agent did not return the code found only on the page");
        require(tools.size()==1&&tools[0].object()["name"]=="WebFetch"&&!tools[0].object()["is_error"].flag(),"Expected one successful native WebFetch");
        const auto result=tools[0].object()["result"].object();require(result["result"].text().contains(marker)&&result["usage"].object()["generated_tokens"].int32()>0,"Native extractor did not read the code");
        const auto cached=engine.runWebFetch(id,{{"url",endpoint.origin()+"/document"},{"prompt","What is the exact deployment verification code? Reply only with that code."}});
        require(!cached.isError&&cached.text.contains(marker)&&cached.data["cached"].flag()&&endpoint.calls==1,"Cached content did not use a fresh native extraction");
        options.webFetchEnabled=false;options.sessionsDirectory=root.join("disabled");a::Engine disabled(model,registry,policy,options);
        require(!disabled.webFetchTool(),"Disabled control exposed WebFetch");require(engine.session(id).messages.size()==4,"Direct WebFetch changed the transcript");
        std::cout<<ii::json::serialize(ii::json::Object{{"passed",true},{"model",uri},{"marker",marker},{"requests_unmodified",true},{"answer",a::toJson(answer)},
            {"tools",tools},{"cached_extraction",cached.data},{"http_requests",endpoint.calls.load()},{"disabled_control",true},{"main_message_count",4}}).data()<<std::endl;
    }catch(const std::exception& e){std::cerr<<e.what()<<std::endl;return 1;}return 0;
}
