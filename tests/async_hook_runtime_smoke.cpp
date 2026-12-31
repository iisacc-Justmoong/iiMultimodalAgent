#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <chrono>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/CommandHooks.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <filesystem>
#include <iostream>
#include <thread>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
void write(const std::string& path,const std::string& bytes) {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openWrite(file,filePathForIO)&&agent_files::write(file,bytes)==bytes.size(),"Cannot write native fixture");
}
template<class F> void waitFor(F condition,int seconds=10) {
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(seconds);
    while(!condition()){require(std::chrono::steady_clock::now()<deadline,"Native async hook deadline expired");std::this_thread::sleep_for(10ms);}
}
}
int main(int argc,char** argv) {
    if(argc!=2)return 2;
    try {
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create native fixture");
        const auto models=root.join("models"),package=models+"/async-fixture";iiFileProvider::fsio::ensureDirectory(package);
        ModelManifest manifest{"async-fixture","qwen2","gguf","Q4_K_M",32768,{"text-generation","chat"},"model.gguf",
            {{"model.gguf",491400032,"74a4da8c9fdbcd15bd1f6d01d621410d31c6fc00986f5eb687824e7b93d7a9db"}}};
        std::error_code error;std::filesystem::create_hard_link(argv[1],(package+"/model.gguf"),error);
        require(!error||agent_ctest::copy(std::string(argv[1]),package+"/model.gguf"),"Cannot provision model weights");
        write(package+"/manifest.json",ii::json::serialize(manifestObject(manifest)));
        ServiceOptions serviceOptions;serviceOptions.modelsDirectory=models;Service service(serviceOptions);
        const auto uri=modelUri(manifest.id);(void)service.loadModel({uri,4096}).get();
        for(const bool rewake:{false,true}) {
            const auto mode=rewake?std::string("rewake"):"context",workspace=root.join(mode);iiFileProvider::fsio::ensureDirectory(workspace);
            const auto code="CHECK_"+agent_ctest::uniqueSuffix().substr(0,10);
            const auto text="Validation code: "+code;
            const auto output=rewake?"printf '%s' '"+text+"' >&2; exit 2"
                :"printf '%s\\n' '"+std::string(ii::json::serialize(ii::json::Object{{"systemMessage",text}}))+"'";
            const auto command="cat > input.json; touch ready; while [ ! -f release ]; do sleep .01; done; "+output;
            const ii::json::Object settings{{"hooks",ii::json::Object{{"Stop",ii::json::Array{ii::json::Object{{"hooks",ii::json::Array{ii::json::Object{
                {"type","command"},{"command",command},{rewake?"asyncRewake":"async",true},{"once",true},{"timeout",120}}}}}}}}}};
            a::CommandHookOptions hookOptions;hookOptions.workingDirectory=workspace;a::CommandHooks hooks(settings,hookOptions);
            a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join(mode+"-sessions");options.projectContext.enabled=false;
            options.compaction.automatic=false;options.hooks={hooks.callback()};
            a::Engine engine(std::make_shared<a::ServiceModel>(service),std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(),options);
            const auto id=engine.createSession(uri,workspace,"When the background validation code arrives, output that code exactly. Never invent a code.").id;
            a::RunRequest request{id,"A background check will provide a validation code. Reply READY while waiting. Once the code arrives, reply with that code exactly."};
            request.generation.temperature=0;request.generation.maxTokens=128;request.maxTurns=4;
            const auto first=engine.run(request).result.get();require(first.status==a::RunStatus::Completed,"Initial native run failed");
            require(first.usage.generatedTokens>0,"No native generation evidence");write(workspace+"/release","go");
            std::string answer;ii::json::Object final;
            if(rewake) {
                waitFor([&]{const auto run=engine.hookStatus(id)["wake_run"].object();return !run.empty()&&run["state"]!="running";},120);
                const auto wake=engine.hookStatus(id)["wake_run"].object();require(wake["state"]=="completed","Native wake failed");
                final=wake["result"].object();answer=final["text"].text();
            }else {
                waitFor([&]{return engine.queuedInputs(id)["count"].int32()==1;});
                request.prompt="Return exactly the validation code provided by the background check.";
                const auto second=engine.run(request).result.get();require(second.status==a::RunStatus::Completed,"Native context run failed");
                final=a::toJson(second);answer=second.text;
            }
            require(answer.contains(code),"Native model did not consume the hidden background validation code");
            engine.close();bool delivered=false;
            for(const auto& message:engine.session(id).messages)if(message.role==a::MessageRole::User&&message.text.contains(code))delivered=true;
            require(delivered,"Missing durable background context");
            std::cout<<ii::json::serialize(ii::json::Object{{"async_hooks",true},{"mode",mode},{"code",code},{"answer",answer},
                {"context_delivered",delivered},{"initial",a::toJson(first)},{"final",final}}).data()<<std::endl;
        }
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}
}
