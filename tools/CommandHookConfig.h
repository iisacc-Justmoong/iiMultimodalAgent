#pragma once


#include <PathInfo.h>

#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <vector>

#include "PrivateFile.h"
#include <iiMultimodalAgent/agent/CommandHooks.h>

namespace iiLocalLLMClient {
inline std::vector<iiMultimodalAgent::agent::Hook> commandHookConfig(const std::string& path,const std::string& workspace,bool modelAvailable=true) {
    if(path.empty())return {};
    const auto canonical=iiFileProvider::fsio::PathInfo(path).canonical();
    if(canonical.empty()||canonical==workspace||canonical.starts_with(workspace.ends_with('/')?workspace:workspace+'/'))
        throw iiLocalLLM::Error(iiLocalLLM::ErrorCode::InvalidArgument,"Command hook configuration must be outside the workspace");
    const auto document=ii::json::read_document(readPrivateFile(path,128*1024)).value_or(ii::json::Item{});
    if(!document.is_object())
        throw iiLocalLLM::Error(iiLocalLLM::ErrorCode::InvalidArgument,"Command hook configuration must be a private JSON object");
    iiMultimodalAgent::agent::CommandHookOptions options;options.workingDirectory=workspace;
    const iiMultimodalAgent::agent::CommandHooks hooks(document.object(),options);
    if(!modelAvailable)for(const auto& hook:hooks.describe()["hooks"].array())if(hook.object()["hook_type"]=="prompt"||hook.object()["hook_type"]=="agent")
        throw iiLocalLLM::Error(iiLocalLLM::ErrorCode::InvalidArgument,hook.object()["hook_type"]=="agent"?"Agent hooks require --model and --models":"Prompt hooks require --model and --models");
    return {hooks.callback()};
}
}
