#pragma once
#include <AgentText.h>


#include <PathInfo.h>

#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <string_view>

#include "PrivateFile.h"
#include <iiMultimodalAgent/agent/GraphQL.h>

namespace iiLocalLLMClient {
inline iiMultimodalAgent::agent::GraphQLOptions graphQLConfig(const std::string& path,const std::string& workspace) {
    using namespace iiMultimodalAgent::agent;
    const auto canonical=iiFileProvider::fsio::PathInfo(path).canonical();
    const auto prefix=workspace.ends_with('/')?workspace:workspace+'/';
#ifdef _WIN32
    const auto name=agent_text::fold(canonical),workspaceRoot=agent_text::fold(workspace),base=agent_text::fold(prefix);
#else
    const auto& name=canonical;const auto& workspaceRoot=workspace;const auto& base=prefix;
#endif
    if(name.empty()||name==workspaceRoot||name.starts_with(base))
        throw std::runtime_error("GraphQL configuration must be private and outside the workspace");
    const auto doc=ii::json::read_document(readPrivateFile(path,1024*1024)).value_or(ii::json::Item{});
    if(!doc.is_object())throw std::runtime_error("Invalid GraphQL configuration");
    const auto root=doc.object();
    for(auto it=root.begin();it!=root.end();++it)
        if(it->first!="endpoints" && it->first!="timeout_ms" && it->first!="max_response_bytes")throw std::runtime_error("Unknown GraphQL configuration field");
    if(!root["endpoints"].is_object())throw std::runtime_error("GraphQL endpoints must be an object");
    GraphQLOptions options;
    auto integer=[&](const char* key,int fallback,int max) {
        const auto value=root.field(std::string_view(key));if(value.missing())return fallback;
        if(!value.is_number() || value.number()!=value.int32() || value.int32()<1 || value.int32()>max)
            throw std::runtime_error("Invalid GraphQL limit");return value.int32();
    };
    options.timeoutMs=integer("timeout_ms",options.timeoutMs,300000);
    options.maxResponseBytes=integer("max_response_bytes",options.maxResponseBytes,8*1024*1024);
    const auto endpoints=root["endpoints"].object();
    for(auto it=endpoints.begin();it!=endpoints.end();++it) {
        if(!it->second.is_object())throw std::runtime_error("GraphQL endpoint must be an object");
        const auto entry=it->second.object();
        for(auto field=entry.begin();field!=entry.end();++field)
            if(field->first!="url" && field->first!="authorization")throw std::runtime_error("Unknown GraphQL endpoint field");
        if(!entry["url"].is_text() || (entry.contains("authorization")&&!entry["authorization"].is_text()))
            throw std::runtime_error("Invalid GraphQL endpoint fields");
        options.endpoints.emplace(it->first,GraphQLEndpoint{entry["url"].text(),entry["authorization"].text()});
    }
    return options;
}
}
