#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <AgentFiles.h>
#include "iiMultimodalAgent/agent/Engine.h"
#include "iiMultimodalAgent/agent/DecisionProtocol.h"
#include <cmath>
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
int main(int argc,char** argv){
    if(argc!=2)return 2;
    try{
        agent_ctest::Workspace root;if(!root.isValid())throw std::runtime_error("Cannot create native decision fixture");
        ModelManifest manifest{"decision-fixture","qwen2","gguf","Q4_K_M",32768,{"text-generation","chat"},"model.gguf",{{"model.gguf",491400032,"74a4da8c9fdbcd15bd1f6d01d621410d31c6fc00986f5eb687824e7b93d7a9db"}}};
        const auto models=root.join("Models/"+manifest.id);iiFileProvider::fsio::ensureDirectory(models);std::error_code error;
        std::filesystem::create_hard_link(argv[1],iiFileProvider::fsio::PathInfo(models).join("model.gguf"),error);
        if(error&&!agent_ctest::copy(std::string(argv[1]),iiFileProvider::fsio::PathInfo(models).join("model.gguf")))throw std::runtime_error("Cannot provision model");
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(models).join("manifest.json"));if(!agent_files::openWrite(file,filePathForIO)||agent_files::write(file,ii::json::serialize(manifestObject(manifest)))<1)throw std::runtime_error("Cannot save model manifest");file.close();
        ServiceOptions so;so.modelsDirectory=root.join("Models");Service service(so);auto uri=modelUri(manifest.id);(void)service.loadModel({uri,4096}).get();
        auto model=std::make_shared<a::ServiceModel>(service);auto registry=std::make_shared<a::ToolRegistry>();const auto workspace=root.join("work");iiFileProvider::fsio::ensureDirectory(workspace);
        int likely=0,valuable=0,modelReturns=0;ii::json::Array modelEvidence,decisions;
        for(const auto& name:{"likely","valuable"}){a::Tool tool;tool.definition={name,name,{{"type","object"}},{},false,false};
            tool.execute=[&,name](const auto&,const auto&){if(name=="likely")++likely;else ++valuable;iiFileProvider::native::Device receipt(false); const auto receiptPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(workspace).join(name+".txt"));if(!agent_files::openWrite(receipt,receiptPathForIO)||agent_files::write(receipt,"executed")!=8)throw std::runtime_error("Cannot write execution receipt");return a::ToolResult{"executed",{{"name",name}}};};registry->add(tool);}
        a::EngineOptions options;options.sessionsDirectory=root.join("sessions");options.projectContext.enabled=false;options.skills.enabled=false;options.compaction.automatic=false;options.toolSearch.enabled=false;
        options.decision.valueUnit="USD";options.decision.inputs=[](const a::DecisionRequest& r){a::DecisionInput input{"USD"};input.evidence.observations={{"verified",r.goal=="low"?"no":"yes"}};
            for(const auto& c:r.candidates){const bool small=c.name=="likely";const auto yes=small?0.99L:c.name=="valuable"?0.8L:0.9L;
                a::DecisionEstimate e{c.id,small?10.0L:100.0L,small?1.0L:10.0L,small?2.0L:5.0L};
                e.states={{"success",{{"verified","yes"}},std::log(yes)},{"failure",{{"verified","yes"}},std::log1p(-yes)},{"success",{{"verified","no"}},std::log(0.1L)},{"failure",{{"verified","no"}},std::log(0.9L)}};input.estimates.push_back(std::move(e));}return input;};
        options.procedures=std::make_shared<a::Procedures>(a::ProcedureOptions{},[&](const ii::json::Object& step,const auto&){a::ProcedureResponse response;
            if(step["kind"]=="decision")decisions.push_back(step["output"]);
            if(step["kind"]=="model"){modelEvidence.push_back(step["output"]);response.action=a::ProcedureAction::Replace;
                if(++modelReturns==1)response.output={{"text",""},{"tool_calls",ii::json::Array{a::toJson(a::ToolCall{"l","likely",{}}),a::toJson(a::ToolCall{"v","valuable",{}})}}};
                else response.output={{"text","VALUE_CONFIRMED"},{"tool_calls",ii::json::Array{}}};}
            return response;});
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);a::Engine engine(model,registry,policy,options);
        GenerationOptions generation;generation.maxTokens=64;generation.temperature=0;
        auto low=engine.createSession(uri,workspace);auto lowResult=engine.run({low.id,"low",generation,3}).result.get();
        if(lowResult.status!=a::RunStatus::Deferred||modelReturns!=0||likely||valuable)throw std::runtime_error("Low probability ran native inference or a tool");
        auto high=engine.createSession(uri,workspace,"Reply with exactly OK. Do not call tools.");auto highResult=engine.run({high.id,"Reply with exactly OK.",generation,3}).result.get();
        if(highResult.status!=a::RunStatus::Completed||highResult.text!="VALUE_CONFIRMED"||modelReturns!=2||valuable!=1||likely!=0||highResult.usage.generatedTokens<=0
            ||!agent_ctest::exists(iiFileProvider::fsio::PathInfo(workspace).join("valuable.txt"))||agent_ctest::exists(iiFileProvider::fsio::PathInfo(workspace).join("likely.txt")))throw std::runtime_error("Value-ranked native execution failed: "+ii::json::serialize(a::toJson(highResult)));
        std::cout<<ii::json::serialize(ii::json::Object{{"low",a::toJson(lowResult)},{"high",a::toJson(highResult)},{"native_model_returns",modelReturns},{"native_model_outputs",modelEvidence},{"decisions",decisions},{"valuable_executions",valuable},{"likely_executions",likely},{"file_receipt_verified",true}})<<'\n';
        return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
