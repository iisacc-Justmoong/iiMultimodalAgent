#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <string>
#include <vector>
#include <set>
#include <memory>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/McpTools.h>
#include <iiMultimodalAgent/agent/McpResult.h>

namespace iiMultimodalAgent::agent {
namespace {
std::string toolName(const std::string& server, const std::string& remote, bool normalized) {
    if(normalized){
        auto identifier=[](std::string value){
            const bool cloud=value.starts_with("claude.ai ");
            value=agent_text::Pattern("[^a-zA-Z0-9_-]").replace(value,"_");
            if(cloud){value=agent_text::Pattern("_+").replace(value,"_");value=agent_text::Pattern("^_|_$").replace(value,"");}
            return value;
        };
        const auto name="mcp__"+identifier(server)+"__"+identifier(remote);
        if(name.size()>128)throw Error(ErrorCode::ResourceLimit,"Normalized MCP tool name exceeds the host limit");
        return name;
    }
    const std::string original = "mcp__" + server + "__" + remote;
    auto name = original; name=agent_text::Pattern("[^A-Za-z0-9_.:-]").replace(name,"_");
    if (name != original || name.size() > 128)
        name = name.substr(0,110) + "__" + std::string(iiFileProvider::native::sha256(original).substr(0,16));
    return name;
}
}
std::vector<Tool> mcpTools(std::shared_ptr<mcp::Client> client, const McpToolOptions& options, CancellationToken token) {
    if (!client || ii::core::trim_ascii(options.serverName).empty()) throw Error(ErrorCode::InvalidArgument, "MCP client and server name are required");
    const auto generation = client->connectionGeneration();
    const auto definitions = client->listTools(token);
    if (generation != client->connectionGeneration())
        throw Error(ErrorCode::RuntimeFailure, "MCP session changed during tool discovery");
    std::vector<Tool> tools; std::set<std::string> names;
    // Compile the complete remote schema set before returning any tool to a host.
    ToolRegistry validation;
    for (const auto& value : definitions) {
        const auto remote = value.object(); const auto remoteName = remote["name"].text();
        Tool tool; tool.isMcp = true; tool.definition.name = toolName(options.serverName, remoteName, options.normalizeNames);
        if (names.contains(tool.definition.name)) throw Error(ErrorCode::AlreadyExists, "MCP tool name collision");
        names.insert(tool.definition.name);
        tool.definition.description = remote["description"].text();
        tool.definition.inputSchema = remote["inputSchema"].object();
        tool.definition.outputSchema = remote["outputSchema"].object();
        tool.definition.readOnly = options.trustAnnotations && remote["annotations"].object()["readOnlyHint"] == true;
        tool.definition.concurrencySafe = tool.definition.readOnly;
        tool.definition.metadata = {{"source", "mcp"}, {"server_name", options.serverName}, {"remote_name", remoteName},
            {"remote_definition", remote}, {"annotations_trusted", options.trustAnnotations}};
        // This hint only restricts unattended agents; it never grants permission.
        if (remote["_meta"].object()["iisacc/userInteraction"] == true)
            tool.definition.metadata["requires_user_interaction"] = true;
        if (!options.appId.empty()) tool.definition.metadata["app_id"] = options.appId;
        tool.execute = [client, remoteName, generation](const ii::json::Object& args, const ToolContext& context) {
            if (generation != client->connectionGeneration())
                throw Error(ErrorCode::RuntimeFailure, "MCP session changed; refresh tool definitions before executing");
            const auto wire = client->callTool(remoteName, args, context.cancellation, context.progress, generation);
            ToolResult result; result.content = wire["content"].array();
            result.data = wire["structuredContent"].object(); result.metadata = wire["_meta"].object();
            result.isError = wire["isError"].flag();
            result.text = detail::mcpTextContent(detail::withStructuredText(result.content, result.data));
            return result;
        };
        validation.add(tool); tools.push_back(std::move(tool));
    }
    return tools;
}
}
