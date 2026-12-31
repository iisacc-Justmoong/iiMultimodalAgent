#include "../ConsumerWorkspace.h"
#include <string>
#include <map>
#include <iiMultimodalAgent/mcp/HttpServer.h>
#include <iiMultimodalAgent/mcp/HttpClient.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iostream>

int main(int argc, char** argv) {
     agent_ctest::Workspace workspace;
    try {
        namespace m = iiMultimodalAgent::mcp; namespace a = iiMultimodalAgent::agent;
        std::map<std::string, m::ServerOptions> exports;
        for (const std::string principal : {"app-alpha", "app-beta"}) {
            auto tools = std::make_shared<a::ToolRegistry>(); a::Tool tool;
            const int value = principal == "app-alpha" ? 37 : 91;
            tool.definition = {"app_value", "Read authenticated app state", {{"type", "object"}}, {}, true, true};
            tool.execute = [value](const auto&, const auto&) { return a::ToolResult{"installed HTTP app", {{"number", value}}}; };
            tools->add(tool);
            a::McpServerOptions options; options.workingDirectory = workspace.path(); options.appId = principal;
            exports.emplace(principal, a::mcpServerOptions(tools, std::make_shared<a::RulePolicy>(), options));
        }
        m::HttpServerOptions transport;
        transport.authenticate = [](const std::string& token) {
            return token == "consumer-alpha-fixture" ? std::string("app-alpha") : token == "consumer-beta-fixture" ? std::string("app-beta") : std::string{};
        };
        m::HttpServer server([exports](const std::string& principal) { return exports.at(principal); }, transport);
        if (!server.listen()) throw std::runtime_error(server.errorString());
        for (const std::string principal : {"alpha", "beta"}) {
            m::HttpOptions options; options.endpoint = server.endpoint();
            options.bearerToken = [principal] { return "consumer-" + principal + "-fixture"; };
            m::HttpClient client(options);
            const auto definitions = client.listTools();
            if (definitions.size() != 2) return 2;
            for(const auto& definition:definitions)if(definition.object().field("_meta").object().field("iisacc/appId") != "app-" + principal)return 2;
            const auto inspection=client.callTool("iiLocalLLM.agent.permissions.get",{});
            if(inspection["isError"].flag()||inspection["structuredContent"].object()["provider"]!="rules")return 4;
            const auto result = client.callTool("app_value", {});
            if (result["isError"].flag() || result["structuredContent"].object()["number"] != (principal == "alpha" ? 37 : 91)) return 3;
        }
        server.close();
        std::cout << "Installed authenticated C++ HTTP MCP server and per-app ToolRegistry factories passed.\n"; return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
