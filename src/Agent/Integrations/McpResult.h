#pragma once
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>

#include <iiMultimodalAgent/mcp/Protocol.h>
#include <optional>

namespace iiMultimodalAgent::agent::detail {
inline std::string mcpTextContent(const ii::json::Array& content) {
    std::vector<std::string> parts;
    for (const auto& value : content) {
        const auto block = value.object(); const auto type = block["type"].text();
        if (type == "text") parts.push_back(block["text"].text());
        else if (type == "resource_link") parts.push_back("Resource: " + block["name"].text() + " (" + block["uri"].text() + ")");
        else if (type == "resource" && block["resource"].object()["text"].is_text()) {
            const auto resource = block["resource"].object();
            parts.push_back(resource["uri"].text() + "\n" + resource["text"].text());
        }
    }
    return ii::core::join_fields(parts, '\n');
}
// Match the reference's false-value no-op; an empty array is an intentional clear.
// Validate before merging hook results so a malformed late reply cannot discard
// a successful earlier replacement. Native C++ callbacks use the same check.
inline std::optional<ii::json::Array> mcpOutputContent(const ii::json::Item& value) {
    if (value.null() || value.missing() || (value.is_boolean() && !value.flag())
        || (value.is_number() && value.number() == 0) || (value.is_text() && value.text().empty())) return std::nullopt;
    if (value.is_text()) return ii::json::Array{ii::json::Object{{"type", "text"}, {"text", value}}};
    if (!value.is_array()) throw Error(ErrorCode::ProtocolError, "updatedMCPToolOutput requires a string or MCP content array");
    const auto content = value.array();
    for (const auto& block : content) mcp::detail::validateContent(block);
    return content;
}
// MCP structuredContent is model-facing output, unlike host-only _meta.
// Keep an existing JSON text block (including pretty-printed JSON) exactly once.
inline ii::json::Array withStructuredText(ii::json::Array content, const ii::json::Object& data) {
    if (data.empty()) return content;
    for (const auto& value : content) {
        const auto block = value.object();
        if (block["type"] != "text") continue;
        const auto parsed = ii::json::read_document(block["text"].text()).value_or(ii::json::Item{});
        if (parsed.is_object() && parsed.object() == data) return content;
    }
    content.push_back(ii::json::Object{{"type", "text"},
        {"text", std::string(ii::json::serialize(data))}});
    return content;
}
}
