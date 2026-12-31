#pragma once
#include <iiSDKCore/Core/Text/Uri.h>

#include <algorithm>


#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <string>
#include <set>

#include <iiMultimodalAgent/Inference.h>
#include <cmath>

namespace iiMultimodalAgent::mcp::detail {
inline void require(bool condition, const std::string& message, ErrorCode code = ErrorCode::ProtocolError) {
    if (!condition) throw Error(code, message);
}
inline std::string key(const ii::json::Item& id) {
    if (id.is_text()) return "s:" + id.text();
    if (id.is_number() && std::isfinite(id.number()) && std::trunc(id.number()) == id.number()
        && std::abs(id.number()) <= 9007199254740991.) return "n:" + std::to_string(id.integer());
    throw Error(ErrorCode::ProtocolError, "JSON-RPC IDs must be strings or safe integers");
}
inline std::string encode(const ii::json::Object& message, int limit) {
    auto bytes = ii::json::serialize(message);
    require(bytes.size() <= limit, "MCP message exceeds the configured frame limit", ErrorCode::ResourceLimit);
    return bytes + '\n';
}
inline std::string encodeValue(const ii::json::Item& message, int limit) {
    require(message.is_object() || message.is_array(), "Invalid JSON-RPC frame");
    const auto bytes = ii::json::serialize(message);
    require(bytes.size() <= limit, "MCP message exceeds the configured frame limit", ErrorCode::ResourceLimit);
    return bytes + '\n';
}
inline ii::json::Object notification(const std::string& method, const ii::json::Object& params = {}) {
    ii::json::Object o{{"jsonrpc", "2.0"}, {"method", method}};
    if (!params.empty()) o["params"] = params;
    return o;
}
inline ii::json::Object rpcError(const ii::json::Item& id, int code, const std::string& message, const ii::json::Item& data = {}) {
    ii::json::Object error{{"code", code}, {"message", message}};
    if (!data.missing() && !data.null()) error["data"] = data;
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", error}};
}
inline void validateRoots(const ii::json::Array& roots) {
    std::set<std::string> seen;
    for (const auto& value : roots) {
        const auto root = value.object();
        const auto url=ii::core::parse_uri(root["uri"].text());
        auto location=url ? ii::core::percent_decode(url->path) : std::optional<std::string>{};
#ifdef _WIN32
        if(location && location->size()>=4 && (*location)[0]=='/' && (*location)[2]==':' && (*location)[3]=='/') location->erase(0,1);
#endif
        require(value.is_object() && url && url->scheme=="file" && url->host.empty()
            && !url->query && !url->fragment && location
            && iiFileProvider::fsio::path(*location).is_absolute() && !location->contains('\\')
            && !std::ranges::contains(ii::core::split_fields(*location, '/'),"..")
            && !seen.contains(root["uri"].text()) && (!root.contains("name") || root["name"].is_text()),
            "MCP roots must have distinct file: URIs and optional string names", ErrorCode::InvalidArgument);
        seen.insert(root["uri"].text());
    }
}
inline void validateContent(const ii::json::Item& value) {
    require(value.is_object(), "MCP content must be an object");
    const auto b = value.object(); const auto type = b["type"].text();
    if (type == "text") require(b["text"].is_text(), "MCP text content is missing text");
    else if (type == "image" || type == "audio")
        require(b["data"].is_text() && b["mimeType"].is_text(), "MCP media content is incomplete");
    else if (type == "resource_link")
        require(b["uri"].is_text() && b["name"].is_text(), "MCP resource link is incomplete");
    else if (type == "resource") {
        const auto r = b["resource"].object();
        require(r["uri"].is_text() && (r["text"].is_text() != r["blob"].is_text()), "MCP embedded resource is incomplete");
    } else throw Error(ErrorCode::ProtocolError, "Unknown MCP content type: " + type);
}
}
