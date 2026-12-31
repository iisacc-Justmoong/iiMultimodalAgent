#pragma once



#include <PathInfo.h>

#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>

#include <iiSDKCore/Process/Process.h>

#include "PrivateFile.h"
#include <iiMultimodalAgent/agent/Subagents.h>
namespace iiLocalLLMClient {
// Standalone hosts opt in to project profiles. User/managed/plugin directories
// and model grants come only from this private, host-owned configuration file.
inline iiMultimodalAgent::agent::SubagentOptions profileConfig(const std::string& path, bool disabled) {
    using namespace iiLocalLLM; using namespace iiMultimodalAgent;agent::SubagentOptions result;result.profiles.enabled=!disabled;
    const auto environment=ii::process::current_environment();
#ifdef _WIN32
    constexpr auto home="USERPROFILE";
#else
    constexpr auto home="HOME";
#endif
    if(environment&&environment->contains(home))result.profiles.homeBoundary=environment->at(home);
    if(path.empty())return result;
    if(disabled)throw Error(ErrorCode::InvalidArgument,"--agent-profiles and --no-agent-profiles cannot be combined");
    const auto doc=ii::json::read_document(readPrivateFile(path,1024*1024)).value_or(ii::json::Item{});
    if(!doc.is_object())throw Error(ErrorCode::InvalidArgument,"Agent profiles configuration must be a JSON object");
    const auto o=doc.object();const std::set<std::string> known{"include_builtins","include_project","project_boundary","user_directory","managed_directory","directories","plugin_directories","overrides","model_aliases","allowed_models"};
    for(auto i=o.begin();i!=o.end();++i)if(!known.contains(i->first))throw Error(ErrorCode::InvalidArgument,"Unknown agent profiles configuration field: "+i->first);
    auto flag=[&](const std::string& key,bool& target){if(!o.contains(key))return;if(!o[key].is_boolean())throw Error(ErrorCode::InvalidArgument,"Agent profiles flag must be boolean: "+key);target=o[key].flag();};
    auto text=[](const ii::json::Item& value){if(!value.is_text()||ii::core::trim_ascii(value.text()).empty()||value.text().size()>4096||value.text().contains('\0'))throw Error(ErrorCode::InvalidArgument,"Invalid agent profiles configuration string");return value.text();};
    const auto base=iiFileProvider::fsio::PathInfo(path).parent();
    auto absolute=[&](const ii::json::Item& value){const auto s=text(value);if(s.starts_with('~')||s.contains("://"))throw Error(ErrorCode::InvalidArgument,"Agent profile directory must be a filesystem path");return iiFileProvider::fsio::path(s).is_absolute()?s:iiFileProvider::fsio::PathInfo(base).join(s);};
    auto directory=[&](const std::string& key,std::string& target){if(o.contains(key))target=absolute(o[key]);};
    auto strings=[&](const std::string& key,std::vector<std::string>& target,bool paths){if(!o.contains(key))return;if(!o[key].is_array()||o[key].array().size()>128)throw Error(ErrorCode::InvalidArgument,"Invalid agent profiles configuration array: "+key);for(const auto& v:o[key].array())target.push_back(paths?absolute(v):text(v));};
    flag("include_builtins",result.profiles.includeBuiltins);flag("include_project",result.profiles.includeProject);
    directory("project_boundary",result.profiles.projectBoundary);directory("user_directory",result.profiles.userDirectory);directory("managed_directory",result.profiles.managedDirectory);
    strings("directories",result.profiles.directories,true);strings("plugin_directories",result.profiles.pluginDirectories,true);strings("allowed_models",result.allowedModels,false);
    for(const auto& key:{"overrides","model_aliases"})if(o.contains(key)&&!o[key].is_object())throw Error(ErrorCode::InvalidArgument,"Agent profiles field must be an object: "+std::string(key));
    result.profiles.overrides=o["overrides"].object();const auto aliases=o["model_aliases"].object();
    if(aliases.size()>128)throw Error(ErrorCode::ResourceLimit,"Too many agent model aliases");
    for(auto i=aliases.begin();i!=aliases.end();++i){const auto key=text(i->first),value=text(i->second);if(key.size()>256||value.size()>256)throw Error(ErrorCode::InvalidArgument,"Agent model alias exceeds limit");result.modelAliases[key]=value;}
    for(const auto& model:result.allowedModels)if(model.size()>256)throw Error(ErrorCode::InvalidArgument,"Allowed agent model exceeds limit");
    return result;
}
}
