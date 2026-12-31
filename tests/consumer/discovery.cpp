#include <iiNetwork/Transport.h>
#include "../ConsumerWorkspace.h"
#include <format>
#include <iiFileProviderNativeDevice.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <iiMultimodalAgent/agent/McpConnections.h>
#include <iiMultimodalAgent/agent/ToolSearch.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/mcp/HttpClient.h>
#include <iostream>
namespace a = iiMultimodalAgent::agent;
int main(int argc, char** argv) {
    
    try {
        agent_ctest::Workspace root;
        auto registry = std::make_shared<a::ToolRegistry>();
        a::Tool tool; tool.definition = {"app.document", "Read the active document", {{"type", "object"}}, {}, true, true, false, true};
        tool.execute = [](const ii::json::Object&, const a::ToolContext&) { return a::ToolResult{"document"}; };
        registry->replace({}, {tool});
        if (a::searchTools(registry->definitions(), "select:app.document").data["matches"].array() != ii::json::Array{"app.document"}) return 1;
        const auto config=root.join("mcp.json");
        iiFileProvider::native::File::write(iiFileProvider::fsio::path(config),R"({"mcpServers":{"disabled":{"disabled":true}}})");
        a::McpConnectionOptions options; options.workingDirectory = root.path(); options.configFiles = {config}; options.refreshIntervalMs = 0;
        a::McpConnections connections(registry, options);
        if (connections.status().front().object()["state"] != "disabled") return 3;
        connections.refresh(); connections.reload(); connections.close();
        if (registry->definitions().size() != 1) return 4;
        // A listening loopback endpoint accepts TCP but never serves HTTP. This
        // exercises the installed deadline exception without an external server.
        ii::runtime::EventLoop events(128);
        ii::network::Listener silent(events);
        if (!silent.listen("127.0.0.1",0)) return 6;
        iiMultimodalAgent::mcp::HttpOptions http;
        http.endpoint = std::format("http://127.0.0.1:{}/mcp",silent.port());
        http.initializeTimeoutMs = 150; http.shutdownTimeoutMs = 0;
        try { iiMultimodalAgent::mcp::HttpClient client(http); return 7; }
        catch (const iiMultimodalAgent::mcp::RequestTimeoutError& error) {
            if (error.code() != iiLocalLLM::ErrorCode::Timeout || error.method() != "initialize"
                || error.timeoutMs() != 150 || error.elapsedMs() < 150 || !error.submitted()) return 8;
        }
        iiFileProvider::native::File::write(iiFileProvider::fsio::path(config),ii::json::serialize(ii::json::Object{{"mcpServers", ii::json::Object{{"silent", ii::json::Object{
            {"type", "http"}, {"url", http.endpoint}, {"initializeTimeoutMs", 300}}}}}}));
        options.limits.initializeTimeoutMs = 150; options.limits.shutdownTimeoutMs = 0;
        a::McpConnections failed(registry, options);
        const auto status = failed.status().front().object();
        const auto timeout = status.field("request_timeout").object();
        if (status["state"] != "failed" || status["error_phase"] != "connect"
            || status["error_elapsed_ms"].integer() < 300 || timeout["method"] != "initialize"
            || timeout["timeout_ms"].int32() != 300 || !timeout["submitted"].flag()) return 10;
        std::cout << "Installed tool search, MCP deadline exception and connection diagnostics verified\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 5; }
}
