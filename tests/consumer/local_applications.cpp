#include "../ConsumerWorkspace.h"
#include <thread>
#include <iiJson/Document.h>
#include <string>
#include <chrono>
#include <iiMultimodalAgent/agent/ObjectTools.h>
#include <iiMultimodalAgent/agent/McpConnections.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iiMultimodalAgent/mcp/LocalApplications.h>
#include <future>
#include <iostream>

namespace a = iiMultimodalAgent::agent;
namespace m = iiMultimodalAgent::mcp;
int main(int argc, char** argv) {
    
    try {
        agent_ctest::Workspace root;
        ii::runtime::EventLoop events(64);
        ii::runtime::CallbackScope owner(events);
        const auto thread = std::this_thread::get_id();
        auto registry = std::make_shared<a::ToolRegistry>();
        registry->add(a::objectTool(owner, {"status", "Read installed consumer state", {{"type", "object"}}, {}, true, true},
            [thread, answer = 42](const ii::json::Object&, const a::ToolContext&) {
                if (thread != std::this_thread::get_id()) throw std::runtime_error("Wrong thread");
                return a::ToolResult{"state", {{"answer", ii::json::Item(answer)}}};
            }, 3000));
        a::McpServerOptions bridge; bridge.workingDirectory = root.path();
        m::LocalApplicationServer server({"com.iisacc.consumer", "Installed consumer", "1"},
            a::mcpServerOptions(registry, std::make_shared<a::RulePolicy>(), bridge), {root.join("apps")});
        if (!server.listen()) throw std::runtime_error(server.errorString());
        const auto found = m::discoverLocalApplications(root.join("apps"));
        if (found.error != iiLocalLLM::ErrorCode::None || found.applications.size() != 1) return 1;
        auto imported = std::make_shared<a::ToolRegistry>();
        a::McpConnectionOptions options; options.workingDirectory = root.path();
        options.localApplicationsDirectory = root.join("apps"); options.refreshIntervalMs = 0;
        a::McpConnections connections(imported, options);
        if (imported->definitions().size() != 2) return 2;
        std::string statusName,inspectionName;
        for(const auto& definition:imported->definitions()) {
            if(definition.metadata["remote_name"]=="status")statusName=definition.name;
            if(definition.metadata["remote_name"]=="iiLocalLLM.agent.permissions.get")inspectionName=definition.name;
        }
        if(statusName.empty()||inspectionName.empty())return 2;
        const auto inspection=imported->get(inspectionName).execute({},{});
        if(inspection.isError||inspection.data["provider"]!="rules")return 6;
        auto tool = imported->get(statusName);
        auto future = std::async(std::launch::async, [&] { return tool.execute({}, {}); });
        auto timer=std::chrono::steady_clock::now();
        while (future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-timer).count() < 5000) {
             (void)events.poll();
             std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto result = future.get();
        if (result.isError || result.data["answer"].int32() != 42) return 3;
        server.close(); connections.refresh();
        if (!imported->definitions().empty() || !m::discoverLocalApplications(root.join("apps")).applications.empty()) return 4;
        std::cout << "Installed local app registration, authenticated discovery, owner-thread dispatch and removal verified\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 5; }
}
