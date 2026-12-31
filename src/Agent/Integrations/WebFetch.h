#pragma once

#include <iiNetwork/Security.h>

#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
struct WebFetchOptions {
    std::string model; // Empty selects the host-bound session model. Never taken from tool arguments.
    bool deferred = true;
    int timeoutMs = 60000, summaryTimeoutMs = 60000;
    int maxContentBytes = 10 * 1024 * 1024;
    int maxMarkdownCharacters = 100000, maxOutputBytes = 400000, maxTokens = 2048;
    int maxRedirects = 10, maxConcurrentFetches = 2;
    int cacheTtlMs = 15 * 60 * 1000, maxCacheBytes = 50 * 1024 * 1024, maxCacheEntries = 128;
    // Exact host-configured origins, including scheme and effective port. These
    // permit private DNS results and HTTP only for that origin, not its redirects.
    std::vector<std::string> privateOrigins;
    ii::network::TlsPolicy sslConfiguration;
};
// Anonymous bounded GET, HTML-to-Markdown and isolated local-model extraction.
// Each instance owns a bounded cache partitioned by ToolContext::sessionId.
// fetch() is a trusted C++ entrypoint. Use tool()/ToolRunner for policy and hooks.
class IIMULTIMODALAGENT_EXPORT WebFetch {
public:
    WebFetch(std::shared_ptr<Model>, WebFetchOptions = {});
    Tool tool(bool deferred = true) const;
    ToolResult fetch(const ii::json::Object&, const ToolContext&) const;
    void clearCache() const;
private:
    class Impl;
    std::shared_ptr<Impl> d;
};
}
