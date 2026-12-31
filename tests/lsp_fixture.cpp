#include <format>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <AgentFiles.h>
#include <iostream>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
int main(int argc,char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    const auto args=std::vector<std::string>(argv,argv+argc);const auto mode=args.size()>1?args[1]:std::string{};iiFileProvider::native::Device log(false); const auto logPathForIO=iiFileProvider::fsio::path(args.size()>2?args[2]:std::string{});
    if(!agent_ctest::openAppend(log,logPathForIO))return 2;
    auto send=[](const ii::json::Object& value){const auto bytes=ii::json::serialize(value);std::cout<<"Content-Length: "<<bytes.size()<<"\r\n\r\n";
        // Split Unicode and body bytes across writes to exercise stream framing.
        for(int i=0;i<bytes.size();i+=7){std::cout.write(bytes.data()+i,std::min(7,int(bytes.size())-i));std::cout.flush();}};
    ii::json::Object document,lastChange;int opened=0,changed=0,attempts=0;
    for(;;){std::string line;int length=-1;while(std::getline(std::cin,line)){if(line=="\r")break;if(line.starts_with("Content-Length:"))length=std::stoi(line.substr(15));}
        if(!std::cin||length<0)return 0;std::string bytes(length,'\0');std::cin.read(bytes.data(),length);if(!std::cin)return 3;
        const auto message=ii::json::read_document(bytes).value_or(ii::json::Item{}).object();agent_files::write(log,bytes+'\n');log.flush();const auto method=message["method"].text();const auto p=message["params"].object();
        if(method=="exit")return 0;
        if(method=="textDocument/didOpen"){document=p["textDocument"].object();++opened;continue;}
        if(method=="textDocument/didChange"){lastChange=p;document["version"]=p["textDocument"].object()["version"];++changed;continue;}
        if(!message.contains("id")||method.empty())continue;
        const auto id=message["id"];ii::json::Item result;
        if(method=="initialize") {
            if(mode=="init-error"){send({{"jsonrpc","2.0"},{"id",id},{"error",ii::json::Object{{"code",-32002},{"message","Initialization rejected"}}}});continue;}
            if(mode=="bad-frame"){std::cout<<"Content-Length: 999999999\r\n\r\n";std::cout.flush();std::this_thread::sleep_for(std::chrono::seconds(5));return 4;}
            ii::json::Object caps{{"positionEncoding",mode=="utf8"?"utf-8":"utf-16"},{"textDocumentSync",ii::json::Object{{"openClose",true},{"change",2}}}};
            for(const auto& key:{"definitionProvider","referencesProvider","hoverProvider","documentSymbolProvider","workspaceSymbolProvider","implementationProvider","callHierarchyProvider"})caps[key]=mode!="unsupported";
            result=ii::json::Object{{"capabilities",caps}};
            send({{"jsonrpc","2.0"},{"id","server-settings"},{"method","workspace/configuration"},{"params",ii::json::Object{{"items",ii::json::Array{ii::json::Object{{"section","fixture"}}}}}}});
        } else if(method=="shutdown")result=nullptr;
        else {
            if(mode=="invalid-result"){send({{"jsonrpc","2.0"},{"id",id},{"result","not a protocol result"}});continue;}
            if(mode=="slow"){std::this_thread::sleep_for(std::chrono::seconds(5));continue;}
            if(mode=="crash")return 9;
            if(mode=="retry"&&++attempts<3){send({{"jsonrpc","2.0"},{"id",id},{"error",ii::json::Object{{"code",-32801},{"message","Content modified"}}}});continue;}
            const auto uri=document["uri"].text();const ii::json::Object range{{"start",ii::json::Object{{"line",0},{"character",0}}},{"end",ii::json::Object{{"line",0},{"character",3}}}};
            const ii::json::Object item{{"name","fixture_fn"},{"kind",12},{"uri",uri},{"range",range},{"selectionRange",range},{"data","opaque-cookie"}};
            if(method=="textDocument/hover") result=ii::json::Object{{"contents",ii::json::Object{{"kind","markdown"},{"value",std::format("한글 opened={} changed={} version={}",opened,changed,document["version"].int32())}}},
                {"observed_position",p["position"]},{"last_change",lastChange},{"opened_text",document["text"]}};
            else if(method=="textDocument/documentSymbol")result=ii::json::Array{item};
            else if(method=="workspace/symbol")result=ii::json::Array{ii::json::Object{{"name","fixture_fn"},{"kind",12},{"location",ii::json::Object{{"uri",uri},{"range",range}}}}};
            else if(method=="textDocument/prepareCallHierarchy")result=ii::json::Array{item};
            else if(method.starts_with("callHierarchy/")){if(p["item"].object()["data"]!="opaque-cookie")return 10;result=ii::json::Array{ii::json::Object{{method.ends_with("incomingCalls")?"from":"to",item},{"fromRanges",ii::json::Array{range}}}};}
            else result=ii::json::Array{ii::json::Object{{"uri",uri},{"range",range}},ii::json::Object{{"uri","file:///outside/secret.cpp"},{"range",range}}};
            send({{"jsonrpc","2.0"},{"method","textDocument/publishDiagnostics"},{"params",ii::json::Object{{"uri",uri},{"version",document["version"]},{"diagnostics",ii::json::Array{ii::json::Object{{"range",range},{"severity",2},{"message","fixture diagnostic"}}}}}}});
        }
        send({{"jsonrpc","2.0"},{"id",id},{"result",result}});
    }
}
