#pragma once


#include <PathInfo.h>

#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <memory>

#include "PrivateFile.h"
#include <iiMultimodalAgent/agent/PermissionSettings.h>

namespace iiLocalLLMClient {
// Only a host command-line configuration can choose settings authority roots.
// Remote callers can inspect the result; they cannot provide this file or mode.
inline std::shared_ptr<const iiMultimodalAgent::agent::PermissionPolicy> permissionConfig(
    const std::string& path,const std::string& workspace,std::vector<iiMultimodalAgent::agent::PermissionRule> cli,
    std::vector<iiMultimodalAgent::agent::PermissionRule> host={},const std::vector<std::string>& additionalDirectories={},
    iiMultimodalAgent::agent::PermissionMode fallback=iiMultimodalAgent::agent::PermissionMode::DontAsk) {
    using namespace iiLocalLLM; using namespace iiMultimodalAgent; namespace a=agent;
    if(path.empty()) {
        a::PermissionSettingsOptions options;options.workingDirectory=workspace;options.enabledSources.clear();
        options.fallbackMode=fallback;options.additionalDirectories=additionalDirectories;
        auto policy=std::make_shared<a::SettingsPermissionPolicy>(options,std::move(cli),std::move(host));
        (void)policy->snapshot();return policy;
    }
    const auto canonical=iiFileProvider::fsio::PathInfo(path).canonical();
    if(canonical.empty()||canonical==workspace||canonical.starts_with(workspace.ends_with('/')?workspace:workspace+'/'))
        throw Error(ErrorCode::InvalidArgument,"Permission settings host configuration must be outside the workspace");
     const auto document=ii::json::read_document(readPrivateFile(path,128*1024)).value_or(ii::json::Item{});
    if(!document.is_object())throw Error(ErrorCode::InvalidArgument,"Permission settings host configuration must be a JSON object");
    const auto object=document.object();
    const std::set<std::string> known{"user_directory","managed_directory","home_directory","enabled_sources","flag_files","settings","mode"};
    for(auto i=object.begin();i!=object.end();++i)if(!known.contains(i->first))throw Error(ErrorCode::InvalidArgument,"Unknown permission settings host field: "+i->first);
    a::PermissionSettingsOptions options;options.workingDirectory=workspace;options.fallbackMode=fallback;
    options.additionalDirectories=additionalDirectories;
    auto text=[](const ii::json::Item& value) {
        if(!value.is_text()||ii::core::trim_ascii(value.text()).empty()||value.text().size()>4096||value.text().contains('\0'))
            throw Error(ErrorCode::InvalidArgument,"Invalid permission settings host string");
        return value.text();
    };
    auto absolute=[&](const ii::json::Item& value) {
        const auto s=text(value);if(s.starts_with('~')||s.contains("://"))throw Error(ErrorCode::InvalidArgument,"Permission settings directory must be a filesystem path");
        return iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::path(s).is_absolute()?s:iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(path).parent()).join(s)).lexically_normal());
    };
    for(auto pair:{std::make_pair("user_directory",&options.userDirectory),std::make_pair("managed_directory",&options.managedDirectory),std::make_pair("home_directory",&options.homeDirectory)})
        if(object.contains(pair.first))*pair.second=absolute(object[pair.first]);
    for(const auto& key:{"enabled_sources","flag_files"})if(object.contains(key)) {
        if(!object[key].is_array()||object[key].array().size()>128)throw Error(ErrorCode::InvalidArgument,"Invalid permission settings host array");
        std::vector<std::string> values;for(const auto& value:object[key].array())values.push_back(std::string(key)=="flag_files"?absolute(value):text(value));
        if(std::string(key)=="flag_files")options.flagFiles=values;else options.enabledSources=values;
    }
    if(object.contains("settings")) {
        if(!object["settings"].is_object())throw Error(ErrorCode::InvalidArgument,"Host settings must be an object");
        options.inlineSettings=object["settings"].object();
    }
    if(object.contains("mode")) {
        const std::map<std::string,a::PermissionMode> modes{{"default",a::PermissionMode::Default},{"acceptEdits",a::PermissionMode::AcceptEdits},
            {"dontAsk",a::PermissionMode::DontAsk},{"bypassPermissions",a::PermissionMode::Bypass},{"plan",a::PermissionMode::Plan}};
        const auto name=text(object["mode"]);if(!modes.contains(name))throw Error(ErrorCode::InvalidArgument,"Unsupported host permission mode");options.modeOverride=modes.at(name);
    }
    auto policy=std::make_shared<a::SettingsPermissionPolicy>(options,std::move(cli),std::move(host));
    // Validate before constructing the service or exposing a transport.
    const auto snapshot=policy->snapshot();
    for(const auto& feature:snapshot.unsupportedFeatures)if(feature.starts_with("permissions."))
        throw Error(ErrorCode::RuntimeUnavailable,"Unsupported permission settings feature: "+feature);
    return policy;
}
}
