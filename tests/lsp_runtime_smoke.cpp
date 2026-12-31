#include "ChildFixture.h"
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <chrono>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool ok,const char* message){if(!ok)throw std::runtime_error(message);}
void write(const std::string& path,const std::string& bytes){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openWrite(file,filePathForIO)&&agent_files::write(file,bytes)==bytes.size(),"Cannot write fixture");}
std::string read(const std::string& path){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openRead(file,filePathForIO),"Cannot read fixture");return agent_files::read(file,file.size());}
}
int main(int argc,char** argv){if(argc!=2&&argc!=4)return 2;
    try {
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create fixture");const auto work=root.join("work");iiFileProvider::fsio::ensureDirectory(work);
        require(agent_ctest::run("git",{"init","-q",work}).code==0,"Cannot initialize fixture repository");
        const auto marker="symbol_"+agent_ctest::uniqueSuffix().substr(0,12);
        const std::string source=("int "+marker+"(int value) { return value + 3; }\nint caller() { return "+marker+"(7); }\nstruct Base { virtual int run() = 0; };\nstruct Impl : Base { int run() override { return caller(); } };\nint main() { Impl x; return x.run(); }\n");write(work+"/main.cpp",source);
        write(work+"/compile_flags.txt","-xc++\n-std=c++20\n-Wno-missing-prototypes\n");
        a::LspServerOptions config;config.name="clangd";config.command=std::string(argv[1]);config.arguments={"--background-index=false","--pch-storage=memory","--log=error","--enable-config=false","--compile-commands-dir="+work};config.extensions={{".cpp","cpp"}};
        a::LspOptions options;options.servers={config};a::Lsp lsp(options);a::ToolContext context;context.sessionId="native";context.workingDirectory=work;
        auto args=[](std::string op,int line,int column,std::string search=std::string()){ii::json::Object result{{"operation",op},{"filePath","main.cpp"},{"line",line},{"character",column}};if(!search.empty())result["query"]=search;return result;};
        ii::json::Object results;
        for(const auto& op:{"goToDefinition","findReferences","hover","documentSymbol","workspaceSymbol","prepareCallHierarchy","incomingCalls","outgoingCalls","goToImplementation"}) {
            int line=1,col=5;if(std::string(op)=="goToDefinition"){line=2;col=ii::core::split_fields(source, '\n')[1].find(marker)+1;}else if(std::string(op)=="outgoingCalls"){line=2;col=5;}else if(std::string(op)=="goToImplementation"){line=3;col=27;}
            auto request=args(op,line,col);if(std::string(op)=="workspaceSymbol")request["query"]=marker;
            const auto result=lsp.query(request,context);std::cerr<<op<<": "<<result.text<<std::endl;
            require(!result.isError&&result.data["resultCount"].int32()>0,"clangd returned no required result");results[op]=result.data;
        }
        require(results["goToDefinition"].object()["data"].array().front().object()["range"].object()["start"].object()["line"].int32(-1)==0,"Definition location is wrong");
        write(work+"/main.cpp",source+"int broken() { return missing_symbol; }\n");lsp.query(args("documentSymbol",1,1),context);ii::json::Object diagnostics;
        for(int i=0;i<100;++i){diagnostics=lsp.status(context);if(ii::json::serialize(diagnostics).contains("missing_symbol"))break;std::this_thread::sleep_for(std::chrono::milliseconds(20));}
        require(ii::json::serialize(diagnostics).contains("missing_symbol"),"clangd did not publish changed-file diagnostics");
        write(work+"/main.cpp",source);lsp.query(args("documentSymbol",1,1),context);ii::json::Object repaired;
        for(int i=0;i<100;++i){repaired=lsp.status(context);if(!repaired["diagnostics"].array().empty()&&repaired["diagnostics"].array().front().object()["diagnostics"].array().empty())break;std::this_thread::sleep_for(std::chrono::milliseconds(20));}
        std::cerr<<"Changed diagnostics: "<<ii::json::serialize(diagnostics).data()<<"\nRepaired diagnostics: "<<ii::json::serialize(repaired).data()<<std::endl;
        require(!repaired["diagnostics"].array().empty()&&repaired["diagnostics"].array().front().object()["version"].int32()==3&&repaired["diagnostics"].array().front().object()["diagnostics"].array().empty(),"clangd did not publish an empty current-version diagnostic set after repair");lsp.close();
        ii::json::Object report{{"passed",true},{"marker",marker},{"operations",results},{"diagnostics_before_repair",diagnostics},{"diagnostics_after_repair",repaired},{"model_tested",argc==4}};
        if(argc==4) {
            const auto uri=std::string(argv[3]),catalog=iiFileProvider::fsio::PathInfo(std::string(argv[2])).join(modelId(uri));const auto manifest=parseModelManifest(ii::json::read_document(read(catalog+"/manifest.json")).value_or(ii::json::Item{}).object());
            const auto models=root.join("models"),package=models+'/'+manifest.id;iiFileProvider::fsio::ensureDirectory(package);
            for(const auto& item:manifest.files){const auto target=package+'/'+item.path;iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(target).parent());std::error_code error;std::filesystem::create_hard_link((catalog+'/'+item.path),target,error);require(!error||agent_ctest::copy(catalog+'/'+item.path,target),"Cannot provision model");}
            write(package+"/manifest.json",ii::json::serialize(manifestObject(manifest)));ServiceOptions so;so.modelsDirectory=models;Service service(so);ModelLoadRequest load{uri,8192};load.options={{"tool_grammar",true},{"enable_thinking",false}};service.loadModel(load).get();
            auto model=std::make_shared<a::ServiceModel>(service);auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>();
            a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("sessions");eo.lsp=options;eo.lsp.deferred=false;eo.projectContext.enabled=false;eo.skills.enabled=false;eo.compaction.automatic=false;eo.toolSearch.enabled=false;ii::json::Array tools;
            eo.hooks.push_back([&](const a::HookInput& input,const auto&){if(input.kind==a::HookKind::AfterTool){tools.push_back(ii::json::Object{{"name",input.call.name},{"arguments",input.call.arguments},{"result",input.result.data},{"is_error",input.result.isError}});}return a::HookResult{};});
            a::Engine engine(model,registry,policy,eo);auto session=engine.createSession(uri,work,"Use LSP documentSymbol to inspect the requested source file. Return the exact function identifier beginning with symbol_. Do not guess names.");
            a::RunRequest request{session.id,"Inspect main.cpp using LSP documentSymbol with line 1 and character 1. Return only the exact function name that begins with symbol_."};request.maxTurns=4;request.generation.maxTokens=512;request.generation.temperature=0;
            const auto result=engine.run(request).result.get();std::cerr<<ii::json::serialize(a::toJson(result)).data()<<std::endl;
            require(result.status==a::RunStatus::Completed&&result.text.contains(marker),"Native model did not return the symbol found only in clangd's results");
            require(tools.size()==1&&tools.front().object()["name"]=="LSP"&&!tools.front().object()["is_error"].flag(),"Expected one successful model LSP tool call");
            require(engine.session(session.id).messages.size()==4,"Unexpected main transcript");engine.runLsp(session.id,args("hover",1,5));require(engine.session(session.id).messages.size()==4,"Host LSP query changed transcript");
            report["answer"]=a::toJson(result);report["tools"]=tools;report["model_requests_unmodified"]=true;report["server_status"]=engine.lspStatus(session.id);engine.endSession(session.id);require(engine.lspStatus(session.id)["servers"].array().empty(),"Session end retained LSP process");report["session_cleanup"]=true;
        }
        std::cout<<ii::json::serialize(report).data()<<std::endl;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}return 0;
}
