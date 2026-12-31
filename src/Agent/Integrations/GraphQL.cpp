#include <iiSDKCore/Core/Text/Uri.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <AgentText.h>
#include "GraphQL.h"
#include "GraphQLTransport.h"
#include <utility>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool value,const char* message,ErrorCode code=ErrorCode::InvalidArgument) {
    if(!value) throw Error(code,message);
}
ii::json::Object nativeExecute(const GraphQLEndpoint& endpoint,const ii::json::Object& payload,
    const CancellationToken& cancellation,int timeout,int maximum) {
    cancellation.throwIfCancelled();
    auto request = detail::graphQLRequest(endpoint, payload, timeout, maximum);
    return detail::graphQLResponse(detail::graphQLExchange(std::move(request), cancellation), cancellation, maximum);
}
}
Tool graphQLTool(GraphQLOptions options,GraphQLExecutor executor) {
    require(!options.endpoints.empty() && options.endpoints.size()<=128 && options.timeoutMs>=1 && options.timeoutMs<=300000
        && options.maxResponseBytes>=1 && options.maxResponseBytes<=8*1024*1024,"Invalid GraphQL host configuration");
    ii::json::Array ids;const agent_text::Pattern validId("^[A-Za-z0-9_.-]{1,64}$");
    for(auto it=options.endpoints.cbegin();it!=options.endpoints.cend();++it) {
        const auto url=ii::core::parse_uri(it->second.url);const auto& authorization=it->second.authorization;
        require(validId.search(it->first).matched() && url && (url->scheme=="https" || url->scheme=="http")
            && !url->fragment
            && authorization.size()<=8192 && !authorization.contains('\r') && !authorization.contains('\n')
            && !authorization.contains('\0'),"Invalid GraphQL endpoint configuration");
        ids.push_back(it->first);
    }
    if(!executor)executor=nativeExecute;
    Tool tool;
    tool.definition={"GraphQL","Execute a GraphQL operation on a host-configured endpoint. Mutations can change remote data.",
        {{"type","object"},{"properties",ii::json::Object{
            {"endpoint",ii::json::Object{{"type","string"},{"enum",ids}}},
            {"query",ii::json::Object{{"type","string"},{"minLength",1},{"maxLength",65536}}},
            {"variables",ii::json::Object{{"type","object"}}},
            {"operation_name",ii::json::Object{{"type","string"},{"maxLength",256}}}}},
            {"required",ii::json::Array{"endpoint","query"}},{"additionalProperties",false}}};
    tool.definition.metadata={{"source","builtin.graphql"}};
    tool.execute=[options=std::move(options),executor=std::move(executor)](const ii::json::Object& args,const ToolContext& context) {
        require(args["endpoint"].is_text() && args["query"].is_text(),"GraphQL endpoint and query are required");
        const auto found=options.endpoints.find(args["endpoint"].text());
        require(found!=options.endpoints.cend(),"Unknown GraphQL endpoint ID");
        const auto query=args["query"].text();
        require(!ii::core::trim_ascii(query).empty() && !query.contains('\0') && query.size()<=65536,"Invalid GraphQL query");
        require(!args.contains("variables") || args["variables"].is_object(),"GraphQL variables must be an object");
        require(!args.contains("operation_name") || (args["operation_name"].is_text() && args["operation_name"].text().size()<=256),"Invalid GraphQL operation name");
        for(auto it=args.begin();it!=args.end();++it)
            require(it->first=="endpoint" || it->first=="query" || it->first=="variables" || it->first=="operation_name","Unknown GraphQL option");
        ii::json::Object payload{{"query",query}};
        if(args.contains("variables"))payload.set("variables",args["variables"]);
        if(args.contains("operation_name"))payload.set("operationName",args["operation_name"]);
        require(ii::json::serialize(payload).size()<=1024*1024,"GraphQL request exceeds byte limit",ErrorCode::ResourceLimit);
        context.cancellation.throwIfCancelled();const auto response=executor(found->second,payload,context.cancellation,options.timeoutMs,options.maxResponseBytes);
        context.cancellation.throwIfCancelled();
        require(response.contains("data") || response.contains("errors"),"GraphQL response lacks data and errors",ErrorCode::ProtocolError);
        require(!response.contains("data") || response["data"].is_object() || response["data"].null(),"Invalid GraphQL data",ErrorCode::ProtocolError);
        require(!response.contains("errors") || (response["errors"].is_array() && !response["errors"].array().empty()),"Invalid GraphQL errors",ErrorCode::ProtocolError);
        if(response.contains("errors"))for(const auto& entry:response["errors"].array())
            require(entry.is_object() && entry.object()["message"].is_text(),"Invalid GraphQL error",ErrorCode::ProtocolError);
        const auto bytes=ii::json::serialize(response);
        require(bytes.size()<=options.maxResponseBytes,"GraphQL response exceeds byte limit",ErrorCode::ResourceLimit);
        return ToolResult{std::string(bytes),response,response.contains("errors")};
    };
    return tool;
}
}
