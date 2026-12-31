#include <iiSDKCore/Core/Text/Uri.h>
#include <iiFileProviderNativeDevice.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/WebFetch.h>
#include <iostream>
namespace a=iiMultimodalAgent::agent;
class Echo final:public a::Model {
    a::ModelReply generate(const a::ModelRequest& request,const iiLocalLLM::CancellationToken&,const std::function<bool(const std::string&)>&)override {
        return {ii::json::read_document(request.messages.back().text).value_or(ii::json::Item{}).object()["content"].text(),{},{}};
    }
};
int main(int argc,char** argv){if(argc<3||argc>4)return 2;
    ii::json::Object result;try {
        const auto url=std::string(argv[1]);a::WebFetchOptions o;o.model="fixture";o.timeoutMs=3000;
        if(argc==4&&std::string(argv[3])=="private")o.privateOrigins={ii::core::parse_uri(url).value().origin()};
        if(std::string(argv[2])!="-"){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(std::string(argv[2]));if(!agent_files::openRead(file,filePathForIO))return 3;
            if(file.size()<=0)return 4;o.sslConfiguration.ca_file=argv[2];}
        a::WebFetch fetch(std::make_shared<Echo>(),o);result=fetch.fetch({{"url",url},{"prompt","Return the page text"}},{"probe"}).data;result["passed"]=true;
    }catch(const std::exception& e){result={{"passed",false},{"error",std::string(e.what())}};}
    std::cout<<ii::json::serialize(result).data()<<std::endl;return 0;
}
