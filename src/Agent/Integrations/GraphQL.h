#pragma once

#include <iiJson/Document.h>
#include <string>
#include <map>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
// Host-owned destinations and credentials. The model only selects an ID.
struct GraphQLEndpoint {
    std::string url;
    std::string authorization;
};
struct GraphQLOptions {
    std::map<std::string,GraphQLEndpoint> endpoints;
    int timeoutMs = 30000;
    int maxResponseBytes = 1024 * 1024;
};
// A host may replace the native transport without coupling the agent to a
// network SDK. The callable is invoked only after normal tool admission.
using GraphQLExecutor = std::function<ii::json::Object(const GraphQLEndpoint&,const ii::json::Object&,
    const CancellationToken&,int,int)>;
[[nodiscard]] IIMULTIMODALAGENT_EXPORT Tool graphQLTool(GraphQLOptions options, GraphQLExecutor executor = {});
}
