#include <iiSDKCore/Core/Text/Arguments.h>
#include <iiSDKCore/Core/Text/Number.h>
#include <thread>
#include <format>
#include <iiFileProviderNative.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <iiMultimodalAgent/agent/Plugins.h>
#include <iostream>
int main(int argc,char** argv){
    try {
        const std::vector<ii::core::Option> optionsSpec={
            {"help","Display usage","","","h"},{"version","Display version","","","v"},
            {"store","Private plugin store directory.","directory"},{"disabled","Install without enabling the plugin."}};
        const auto parser=ii::core::parse_arguments(std::vector<std::string>(argv+1,argv+argc),optionsSpec);
        if(parser.present("version")) {std::cout<<"iimagent-plugins "<<IILOCALLLM_APP_VERSION<<'\n';return 0;}
        if(parser.present("help")){
            std::cout<<"iimagent-plugins --store DIRECTORY [--disabled] install | enable | disable | uninstall | list | inspect [TARGET]\n"<<ii::core::option_help(optionsSpec);
            return parser.present("help")?0:2;
        }
        const auto args=parser.positionals;
        if(!parser.present("store")||parser.get("store").empty()||args.empty()||args.size()>2)
            throw std::runtime_error("--store and an action are required");
        const auto action=args[0];
        if(std::set<std::string>{"list","inspect"}.contains(action)?args.size()!=1:args.size()!=2)
            throw std::runtime_error("Wrong number of action arguments");
        if(parser.present("disabled")&&action!="install")throw std::runtime_error("--disabled requires install");
        iiMultimodalAgent::agent::PluginStore store({iiFileProvider::fsio::PathInfo(parser.get("store")).absolute()});ii::json::Object result;
        if(action=="install")result=store.install(iiFileProvider::fsio::PathInfo(args[1]).absolute(),!parser.present("disabled")).toJson(true);
        else if(action=="list")result={{"plugins",store.list()}};
        else if(action=="inspect")result=store.snapshot().toJson();
        else if(action=="enable"||action=="disable"){store.setEnabled(args[1],action=="enable");result={{"changed",true},{"reload_requires_restart",true}};}
        else if(action=="uninstall"){store.uninstall(args[1]);result={{"removed",true},{"cache_and_data_retained",true},{"reload_requires_restart",true}};}
        else throw std::runtime_error("Unknown plugin action");
        std::cout<<ii::json::serialize(result).data()<<std::endl;return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}
}
