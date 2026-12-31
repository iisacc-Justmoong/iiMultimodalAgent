#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <memory>

#include <iiMultimodalAgent/agent/ProjectMemory.h>

namespace iiMultimodalAgent::agent {
struct MemoryRecallOptions {
    bool enabled = true; // Active only when the host enables project memory.
    std::string model; // Empty selects the conversation's local model.
    int timeoutMs = 30000;
    int maxSelectedFiles = 5;
    int maxInputBytes = 64 * 1024;
    int maxOutputBytes = 4096;
    int maxTokens = 256;
    int maxFileBytes = 4096;
    int maxFileLines = 200;
    int maxContextBytes = 60 * 1024;
};
// Model-ranked topic recall. Selection reads only host-scoped note metadata;
// attachment revalidates exact bytes and records complete/partial file reads.
class IIMULTIMODALAGENT_EXPORT MemoryRecall {
public:
    MemoryRecall(std::shared_ptr<ProjectMemory>,std::shared_ptr<Model>,MemoryRecallOptions = {});
    ii::json::Object select(const std::string& workspace,const std::string& model,const std::string& query,
        const std::vector<Message>& visible = {},const CancellationToken& = {}) const;
    std::vector<Message> attach(ii::json::Object& selection,const ToolContext&,const std::vector<Message>& visible = {}) const;
    bool enabled() const;
    static std::vector<std::string> observedPaths(const std::vector<Message>&);
    static std::vector<std::string> recentSuccessfulTools(const std::vector<Message>&);
private:
    std::shared_ptr<ProjectMemory> memory_;
    std::shared_ptr<Model> model_;
    MemoryRecallOptions options_;
};
}
