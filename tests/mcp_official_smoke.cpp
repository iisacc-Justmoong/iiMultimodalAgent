#include "ChildFixture.h"
#include <LanguageLocation.h>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <chrono>
#include <memory>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/McpTools.h>
#include <iiMultimodalAgent/mcp/HttpClient.h>
#include <iostream>

int main(int argc, char** argv) {
    
    if (argc != 3 && argc != 4) return 2;
    try {
        agent_ctest::Workspace directory;
        const auto secret = "MCP_" + iiLocalLLM::detail::requestId();
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(directory.join("secret.txt"));
        if (!agent_files::openWrite(file,filePathForIO) || agent_files::write(file,secret) < 1) throw std::runtime_error("Cannot create fixture");
        file.close();
        iiMultimodalAgent::mcp::StdioOptions options;
        options.program = std::string(argv[1]); options.arguments = {"-B", std::string(argv[2]), file.name()};
        // This oracle checks interoperability, not cold Python import speed.
        // Keep production defaults and deterministic timeout tests unchanged.
        constexpr int peerStartupMs = 30000;
        options.initializeTimeoutMs = peerStartupMs;
        auto startup=std::chrono::steady_clock::now();startup=std::chrono::steady_clock::now();
        iiMultimodalAgent::mcp::ClientOptions config;
        config.roots = {ii::json::Object{{"uri", agent_location::uri(directory.path())}}};
        std::optional<agent_ctest::Conversation> server;
        std::shared_ptr<iiMultimodalAgent::mcp::Client> client;
        if (argc == 4) {
            options.arguments.push_back("streamable-http");
            server.emplace(agent_ctest::launch(options.program,options.arguments,{},nullptr));
            http.endpoint=ii::core::trim_ascii(server->line(peerStartupMs));
            client = std::make_shared<iiMultimodalAgent::mcp::HttpClient>(http, config);
        } else client = std::make_shared<iiMultimodalAgent::mcp::StdioClient>(options, config);
        std::cout << "Official MCP peer initialized in " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-startup).count() << " ms.\n";
        auto check = [](bool ok, const char* message) { if (!ok) throw std::runtime_error(message); };
        check(client->protocolVersion() == "2025-11-25", "Wrong protocol negotiation");
        check(client->listTools().size() == 2, "Official tools not discovered");
        check(client->listResources().size() == 1, "Official resources not discovered");
        check(client->listPrompts().size() == 1, "Official prompts not discovered");
        check(client->readResource("fixture://secret")["contents"].array()[0].object()["text"] == secret, "Resource bytes changed");
        check(client->getPrompt("summarize", {{"topic", "MCP"}})["messages"].array()[0].object()["content"].object()["text"] == "Summarize MCP", "Prompt changed");
        int progress = 0;
        const auto result = client->callTool("read_secret", {}, {}, [&](const ii::json::Object&) { ++progress; });
        check(progress == 2 && result["structuredContent"].object()["value"] == secret, "Structured tool result or progress lost");
        check(client->callTool("inspect_roots", {})["structuredContent"].object()["count"].int32() == 1, "Reverse roots request failed");
        auto tools = iiMultimodalAgent::agent::mcpTools(client, {"oracle", "com.iisacc.fixture", true});
        iiMultimodalAgent::agent::ToolRegistry registry;
        for (auto& tool : tools) registry.add(std::move(tool));
        check(registry.definitions().size() == 2, "MCP agent adapter failed");
        client->close();
        std::cout << (argc == 4 ? "Streamable HTTP: " : "stdio: ") << "Official MCP Python SDK 1.26.0: initialize, tools, structured output, progress, resources, prompts and reverse roots passed.\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
