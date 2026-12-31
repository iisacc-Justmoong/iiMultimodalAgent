#include <iiFileProviderNativeDevice.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <filesystem>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/CommandHooks.h>
#include <iostream>
int main(int argc,char** argv) {
    
    if(argc!=3)return 2;
    try {
        namespace a=iiMultimodalAgent::agent;
        a::CommandHookOptions options;options.workingDirectory=iiFileProvider::fsio::text(std::filesystem::current_path());options.environment={};options.timeoutMs=3000;
        if(std::string(argv[2])!="-") {
            iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(std::string(argv[2]));if(!agent_files::openRead(file,filePathForIO))return 3;
            if(file.size()<=0)return 4;
            options.httpSslConfiguration.ca_file=argv[2];
        }
        const ii::json::Object hook{{"type","http"},{"url",std::string(argv[1])}};
        const ii::json::Object config{{"hooks",ii::json::Object{{"PreToolUse",ii::json::Array{ii::json::Object{{"hooks",ii::json::Array{hook}}}}}}}};
        const auto result=a::CommandHooks(config,options).callback()({a::HookKind::BeforeTool,"tls-session","tls-run",{"call","Write",{{"path","file.txt"},{"content","TLS_INPUT"}}},{},{}},{});
        std::cout<<ii::json::serialize(ii::json::Object{{"feedback",result.feedback},{"diagnostics",result.diagnostics}}).data()<<std::endl;
        return 0;
    } catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
