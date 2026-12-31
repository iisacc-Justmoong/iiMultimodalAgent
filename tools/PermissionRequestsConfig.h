#pragma once


#include <PathInfo.h>

#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <map>

#include "PrivateFile.h"
#include <iiMultimodalAgent/agent/PermissionRequests.h>
#include <cmath>

namespace iiLocalLLMClient {
inline std::optional<iiMultimodalAgent::agent::PermissionRequestsOptions> permissionRequestsConfig(const std::string& path,const std::string& workspace) {
    using namespace iiLocalLLM; using namespace iiMultimodalAgent;
    if(path.empty())return std::nullopt;
    const auto canonical=iiFileProvider::fsio::PathInfo(path).canonical();
    if(canonical.empty()||canonical==workspace||canonical.starts_with(workspace.ends_with('/')?workspace:workspace+'/'))
        throw Error(ErrorCode::InvalidArgument,"Permission request host configuration must be outside the workspace");
    const auto document=ii::json::read_document(readPrivateFile(path,128*1024)).value_or(ii::json::Item{});
    if(!document.is_object())throw Error(ErrorCode::InvalidArgument,"Permission request configuration must be a JSON object");
    agent::PermissionRequestsOptions options;
    const std::map<std::string,int*> fields{{"timeout_ms",&options.timeoutMs},{"max_pending",&options.maxPending},
        {"max_history",&options.maxHistory},{"max_request_bytes",&options.maxRequestBytes},{"max_pending_bytes",&options.maxPendingBytes}};
    const auto object=document.object();
    for(auto it=object.begin();it!=object.end();++it) {
        if(!fields.contains(it->first)||!it->second.is_number()||it->second.number()<1||it->second.number()>67108864
            ||std::floor(it->second.number())!=it->second.number())throw Error(ErrorCode::InvalidArgument,"Invalid permission request setting: "+it->first);
        *fields.at(it->first)=it->second.int32();
    }
    agent::PermissionRequests validate(options);return options;
}
}
