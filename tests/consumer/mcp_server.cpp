#include "../ConsumerWorkspace.h"
#include <iiJson/Document.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iostream>

int main(int argc, char** argv) {
     agent_ctest::Workspace workspace;
    try {
        namespace a = iiMultimodalAgent::agent;
        auto tools = std::make_shared<a::ToolRegistry>(); a::Tool tool;
        tool.definition = {"app_value", "Read app state", {{"type", "object"}}, {}, true, true};
        tool.execute = [](const auto&, const auto&) { return a::ToolResult{"installed app", {{"number", 37}}}; }; tools->add(tool);
        a::McpServerOptions options; options.workingDirectory = workspace.path(); options.appId = "com.iisacc.consumer";
        iiMultimodalAgent::mcp::ServerSession session(a::mcpServerOptions(tools, std::make_shared<a::RulePolicy>(), options));
        auto take = [&] { auto messages = session.takeMessages(2000); if (messages.size() != 1) throw std::runtime_error("MCP response missing"); return messages[0].object(); };
        session.receive({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", ii::json::Object{{"protocolVersion", "2025-11-25"},
            {"capabilities", ii::json::Object{}}, {"clientInfo", ii::json::Object{{"name", "consumer"}, {"version", "1"}}}}}});
        if (!take()["result"].object()["capabilities"].object().contains("tools")) return 2;
        session.receive({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
        session.receive({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/call"}, {"params", ii::json::Object{{"name", "app_value"}}}});
        const auto result = take()["result"].object();
        if (result["isError"].flag() || result["structuredContent"].object()["number"] != 37) return 3;
        session.close();
        std::cout << "Installed C++ MCP server and app ToolRegistry bridge passed.\n"; return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
