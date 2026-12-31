#include "NativeFixture.h"
#include <iiJson/Document.h>
#include <string>
#include <vector>
// Independent stdio peer for plugin process, argument and environment tests.
#include <iostream>
int main(int argc,char** argv){
    std::string line;
    while(std::getline(std::cin,line)){
        const auto request=ii::json::read_document(std::string(line)).value_or(ii::json::Item{}).object();
        if(!request.contains("id"))continue;
        const auto method=request["method"].text();ii::json::Object result;
        if(method=="initialize")result={{"protocolVersion","2025-11-25"},{"capabilities",ii::json::Object{{"tools",ii::json::Object{}}}},{"serverInfo",ii::json::Object{{"name","plugin-peer"},{"version","1"}}}};
        else if(method=="tools/list")result={{"tools",ii::json::Array{ii::json::Object{{"name","echo"},{"description","Return the independently observed plugin process configuration."},
            {"inputSchema",ii::json::Object{{"type","object"},{"properties",ii::json::Object{}}}},{"annotations",ii::json::Object{{"readOnlyHint",true}}}}}}};
        else if(method=="tools/call"){
            const ii::json::Object observed{{"root",agent_ctest::environment("CLAUDE_PLUGIN_ROOT")},{"data",agent_ctest::environment("CLAUDE_PLUGIN_DATA")},
                {"argument",argc>1?std::string(argv[1]):std::string{}},{"secret",agent_ctest::environment("PLUGIN_SECRET")}};
            result={{"content",ii::json::Array{ii::json::Object{{"type","text"},{"text",std::string(ii::json::serialize(observed))}}}},{"structuredContent",observed}};
        }else if(method=="ping")result={};
        else {std::cout<<ii::json::serialize(ii::json::Object{{"jsonrpc","2.0"},{"id",request["id"]},{"error",ii::json::Object{{"code",-32601},{"message","Unknown method"}}}}).data()<<std::endl;continue;}
        std::cout<<ii::json::serialize(ii::json::Object{{"jsonrpc","2.0"},{"id",request["id"]},{"result",result}}).data()<<std::endl;
    }
}
