#include "../ConsumerWorkspace.h"
#include <PathInfo.h>
#include <FileOperations.h>
#include <iiMultimodalAgent/agent/ShellTasks.h>
#include <iostream>
namespace a = iiMultimodalAgent::agent;
int main(int argc, char** argv) {
    
    try {
        agent_ctest::Workspace root;
        const auto workspace = root.join("workspace"); iiFileProvider::fsio::ensureDirectory(workspace);
        auto shells = std::make_shared<a::ShellTasks>(workspace, root.join("state"));
        auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, workspace, shells);
        a::ToolRunner runner(registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        a::ToolContext context{"installed-application", "installed-run", workspace};
        const auto start = runner.run({"start", "Bash", {{"command", "sleep 0.1; printf installed-shell"}, {"run_in_background", true}}}, context);
        const auto id = start.data["backgroundTaskId"].text(); if (start.isError || id.empty()) return 1;
        const auto output = runner.run({"read", "TaskOutput", {{"task_id", id}, {"timeout", 5000}}}, context);
        if (output.isError || output.data["task"].object()["output"] != "installed-shell") return 2;
        const auto active = shells->start(context, "sleep 30"); const auto stopped = shells->stop(context.sessionId, active["task_id"].text());
        if (stopped["status"] != "killed") return 3;
        shells->close(); a::ShellTasks reopened(workspace, root.join("state"));
        if (reopened.output(context.sessionId, id, false, 0, 0, 1024)["task"].object()["status"] != "completed") return 4;
        std::cout << "Installed shell ABI, native process, output, stop and persistent history verified\n"; return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 5; }
}
