#pragma once


#include <PathInfo.h>

#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>

#include "PrivateFile.h"
#include <iiMultimodalAgent/agent/DecisionProtocol.h>
namespace iiLocalLLMClient {
inline iiMultimodalAgent::agent::DecisionOptions decisionConfig(const std::string& path,const std::string& workspace){
    using namespace iiLocalLLM; using namespace iiMultimodalAgent;if(path.empty())return {};
    const auto canonical=iiFileProvider::fsio::PathInfo(path).canonical();
    if(canonical.empty()||canonical==workspace||canonical.starts_with(workspace.ends_with('/')?workspace:workspace+'/'))throw Error(ErrorCode::InvalidArgument,"Decision host configuration must be outside the agent workspace");
    auto document=ii::json::read_document(readPrivateFile(path,1024*1024)).value_or(ii::json::Item{});
    if(!document.is_object())throw Error(ErrorCode::InvalidArgument,"Decision configuration must be a JSON object");
    return agent::decisionOptionsFromJson(document.object());
}
}
