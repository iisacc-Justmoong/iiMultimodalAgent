#pragma once



#include <PathInfo.h>

#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <map>
#include <set>


#include <AgentText.h>

#include "PrivateFile.h"
#include <functional>

namespace iiLocalLLMClient {
inline bool containsPath(const std::string& root, const std::string& path) {
    return path == root || path.starts_with(root.ends_with('/') ? root : root + '/');
}
// Immutable host-owned app identities; remote clientInfo and appId are not credentials.
inline std::function<std::string(const std::string&)> mcpCredentials(const std::string& path, const std::string& workspace) {
    const auto canonical = iiFileProvider::fsio::PathInfo(path).canonical();
    if (canonical.empty() || containsPath(workspace, canonical))
        throw std::runtime_error("MCP credentials must be an existing private file outside the workspace");
    
    const auto document = ii::json::read_document(readPrivateFile(path)).value_or(ii::json::Item{});
    if (!document.is_object()
        || document.object().empty() || document.object().size() > 64)
        throw std::runtime_error("MCP credentials must map 1 to 64 client IDs to distinct private tokens");
    const agent_text::Pattern id(agent_text::anchor("[A-Za-z0-9][A-Za-z0-9._-]{0,127}"));
    const agent_text::Pattern secret(agent_text::anchor("[A-Za-z0-9_-]{32,256}"));
    std::map<std::string, std::string> entries; std::set<std::string> unique;
    const auto object = document.object();
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (!id.search(it->first).matched() || !it->second.is_text() || !secret.search(it->second.text()).matched())
            throw std::runtime_error("MCP credential client ID or token has an invalid format");
        const auto digest = ii::core::decode_hex(iiFileProvider::native::sha256(it->second.text())).value();
        if (unique.contains(digest)) throw std::runtime_error("MCP client tokens must be distinct");
        unique.insert(digest); entries.emplace(it->first,digest);
    }
    return [entries](const std::string& token) {
        if (token.size() < 32 || token.size() > 256) return std::string{};
        const auto digest = ii::core::decode_hex(iiFileProvider::native::sha256(token)).value();
        std::string principal;
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            unsigned difference = 0;
            for (std::ptrdiff_t n = 0; n < digest.size(); ++n) difference |= unsigned(static_cast<unsigned char>(digest[n]) ^ static_cast<unsigned char>(it->second[n]));
            if (!difference) principal = it->first;
        }
        return principal;
    };
}
}
