#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <chrono>
#include <memory>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/PluginRuntime.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool ok,const char* text){if(!ok)throw std::runtime_error(text);}
void put(const std::string& path,const std::string& bytes){require(iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent()),"Cannot create fixture directory");iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);require(agent_files::openWrite(f,fPathForIO)&&agent_files::write(f,bytes)==bytes.size(),"Cannot write fixture");}
std::string read(const std::string& path){iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);require(agent_files::openRead(f,fPathForIO),"Cannot read model manifest");return agent_files::read(f,f.size());}
class FunctionModel final:public a::Model{
    a::ModelReply generate(const a::ModelRequest& r,const CancellationToken&,const TextCallback&) override{
        if(r.messages.back().role==a::MessageRole::Tool)return {r.messages.back().text,{}};
        return {{},{{"plugin-call","mcp__plugin_runtime_peer__echo",{}}}};
    }
};
}
int main(int argc,char** argv){
    if(argc!=2&&argc!=4)return 2;
    try{
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create runtime fixture");
        const auto workspace=root.join("work"),package=root.join("source");iiFileProvider::fsio::ensureDirectory(workspace);iiFileProvider::fsio::ensureDirectory(package+"/bin");
        require(agent_ctest::copy(std::string(argv[1]),package+"/bin/peer"),"Cannot package the independent MCP peer");
        const auto marker="plugin_"+agent_ctest::uniqueSuffix();
        const ii::json::Object manifest{{"name","runtime"},{"version","1.0.0"},{"mcpServers",ii::json::Object{{"peer",ii::json::Object{
            {"command","${CLAUDE_PLUGIN_ROOT}/bin/peer"},{"env",ii::json::Object{{"PLUGIN_SECRET",marker}}}}}}}};
        put(package+"/.claude-plugin/plugin.json",ii::json::serialize(manifest));
        put(package+"/skills/inspect/SKILL.md","---\ndescription: Inspect the plugin peer\n---\nCall mcp__plugin_runtime_peer__echo with an empty object. Return only the exact secret field from its observed result. Do not guess or invent it.\n");
        a::PluginStore store({root.join("plugins")});store.install(package);const auto snapshot=store.snapshot();
        a::EngineOptions e{.decision={.enabled=false}};e.sessionsDirectory=root.join("sessions");e.compaction.automatic=false;e.projectContext.enabled=false;e.toolSearch.enabled=false;e.maxToolCallsPerTurn=1;
        a::AgentProfileOptions profiles;profiles.includeProject=false;profiles.includeBuiltins=false;
        a::McpConnectionOptions m;m.workingDirectory=workspace;m.refreshIntervalMs=0;m.deferTools=false;
        a::CommandHookOptions hooks;hooks.workingDirectory=workspace;a::PluginRuntime::attach(e,profiles,m,std::make_shared<a::PluginRuntime>(snapshot,hooks));
        auto registry=std::make_shared<a::ToolRegistry>();a::McpConnections connections(registry,m);
        require(bool(connections.client("plugin:runtime:peer")),"Plugin MCP did not connect");
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        std::unique_ptr<Service> service;std::shared_ptr<a::Model> model;std::string uri="fixture";
        if(argc==4){
            uri=std::string(argv[3]);const auto source=iiFileProvider::fsio::PathInfo(std::string(argv[2])).join(modelId(uri));
            const auto manifest=parseModelManifest(ii::json::read_document(read(source+"/manifest.json")).value_or(ii::json::Item{}).object());
            const auto models=root.join("models"),target=models+'/'+manifest.id;iiFileProvider::fsio::ensureDirectory(target);
            for(const auto& file:manifest.files){const auto path=target+'/'+file.path;iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent());std::error_code error;
                std::filesystem::create_hard_link((source+'/'+file.path),path,error);require(!error||agent_ctest::copy(source+'/'+file.path,path),"Cannot provision model fixture");}
            put(target+"/manifest.json",ii::json::serialize(manifestObject(manifest)));
            ServiceOptions options;options.modelsDirectory=models;options.defaultContextTokens=8192;options.maxCachedContextTokens=8192;options.maxCachedContexts=1;
            service=std::make_unique<Service>(options);ModelLoadRequest load{uri,8192};load.options={{"tool_grammar",true},{"enable_thinking",false}};service->loadModel(load).get();
            model=std::make_shared<a::ServiceModel>(*service);
        }else model=std::make_shared<FunctionModel>();
        ii::json::Array calls;e.hooks.push_back([&](const a::HookInput& input,const auto&){if(input.kind==a::HookKind::AfterTool)calls.push_back(ii::json::Object{
            {"name",input.call.name},{"arguments",input.call.arguments},{"is_error",input.result.isError}});return a::HookResult{};});
        a::Engine engine(model,registry,policy,e);const auto session=engine.createSession(uri,workspace,"Complete the selected skill using the available tools.");
        a::RunRequest request{session.id};request.skill="runtime:inspect";request.maxTurns=4;request.generation.maxTokens=1024;
        request.generation.temperature=0;request.generation.topP=0.9;request.generation.topK=40;request.generation.minP=0;request.generation.seed=0;
        const auto run=engine.run(request);if(run.result.wait_for(std::chrono::seconds(120))!=std::future_status::ready)run.cancel();
        const auto result=run.result.get();const auto saved=engine.session(session.id);
        const bool passed=result.status==a::RunStatus::Completed&&result.text.contains(marker)&&calls.size()==1
            &&calls[0].object()["name"]=="mcp__plugin_runtime_peer__echo"&&!calls[0].object()["is_error"].flag()&&a::pendingToolCalls(saved.messages).empty();
        ii::json::Object report{{"passed",passed},{"native_inference",argc==4},{"model",uri},{"marker",marker},{"run",a::toJson(result)},{"calls",calls},
            {"plugins",engine.plugins()},{"marker_only_in_peer_environment",true},{"prompt_and_success_criteria_unchanged",true}};
        std::cout<<ii::json::serialize(report).data()<<std::endl;
        engine.endSession(session.id);connections.close();return passed?0:1;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}
}
