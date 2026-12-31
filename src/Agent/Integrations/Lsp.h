#pragma once

#include <iiSDKCore/Process/Process.h>

#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
struct LspServerOptions {
    std::string name, command;
    std::vector<std::string> arguments;
    std::map<std::string,std::string> extensions; // Including leading dot; value is the LSP languageId.
    ii::process::Environment environment = ii::process::current_environment().value_or(ii::process::Environment{});
    ii::json::Object initializationOptions, settings;
};
struct LspOptions {
    std::vector<LspServerOptions> servers; // Trusted host configuration, never model arguments.
    bool deferred=true;
    std::vector<std::string> protectedPaths;
    int requestTimeoutMs=30000, startupTimeoutMs=15000;
    int maxMessageBytes=16*1024*1024, maxDocumentBytes=10000000;
    int maxResultCharacters=100000, maxInstances=16, maxDocuments=128, maxQueuedRequests=16;
};
// Persistent language servers are isolated by owner session, workspace and config.
// Construct/destroy off the UI thread. query() is a trusted host entrypoint;
// tool()/ToolRunner additionally apply hooks and invocation permission requests.
class IIMULTIMODALAGENT_EXPORT Lsp {
public:
    explicit Lsp(LspOptions,std::shared_ptr<const PermissionPolicy> = {});
    ~Lsp();
    Lsp(const Lsp&)=delete;
    Lsp& operator=(const Lsp&)=delete;
    Tool tool(bool deferred=true) const;
    ToolResult query(const ii::json::Object&,const ToolContext&) const;
    ii::json::Object status(const ToolContext&) const;
    void closeSession(const std::string&);
    void close();
private:
    class Impl;
    std::shared_ptr<Impl> d;
};
// Strict schema for explicitly host-selected configuration JSON. No discovery,
// downloads or evaluation of project commands/environment expansion occurs.
IIMULTIMODALAGENT_EXPORT LspOptions lspOptionsFromJson(const ii::json::Object&);
}
