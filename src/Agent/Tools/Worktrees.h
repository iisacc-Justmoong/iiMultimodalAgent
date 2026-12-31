#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
struct WorktreeOptions {
    bool enabled=false, deferred=true, fetchMissingBase=true;
    std::string directory; // Trusted host location; empty uses a sibling of the repository.
    std::string gitProgram="git", baseRef;
    int commandTimeoutMs=30000, maxOutputBytes=4*1024*1024;
    std::vector<std::string> sparsePaths;
    // Trusted host adapters for non-Git VCS; never supplied by a model or API caller.
    std::function<std::string(const std::string&,const ToolContext&)> create;
    std::function<void(const std::string&,const ToolContext&)> remove;
};
struct WorktreeView {
    std::string originalDirectory, directory;
    std::uint64_t revision=0;
    ii::json::Object state;
};
// Durable ownership and Git lifecycle. No process-wide cwd mutation occurs.
// Engine coordinates execution admission around transitions; tools are serial barriers.
class IIMULTIMODALAGENT_EXPORT Worktrees {
public:
    Worktrees(std::string stateDirectory,WorktreeOptions={});
    ~Worktrees();
    Worktrees(const Worktrees&)=delete;
    Worktrees& operator=(const Worktrees&)=delete;
    WorktreeView view(const ToolContext&) const;
    ii::json::Object status(const ToolContext&) const;
    Tool enterTool(bool deferred=true) const;
    Tool exitTool(bool deferred=true) const;
    ToolResult enter(const ii::json::Object&,const ToolContext&) const;
    ToolResult exit(const ii::json::Object&,const ToolContext&) const;
private:
    class Impl;
    std::shared_ptr<Impl> d;
};
IIMULTIMODALAGENT_EXPORT WorktreeOptions worktreeOptionsFromJson(const ii::json::Object&);
}
