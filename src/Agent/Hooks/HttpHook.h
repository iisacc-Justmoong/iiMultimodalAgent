#pragma once

#include <iiNetwork/Address.h>

#include <iiJson/Document.h>
#include <string>
#include <map>
#include <set>

#include <iiMultimodalAgent/agent/CommandHooks.h>

namespace iiMultimodalAgent::agent::detail {
struct HttpHook {
    std::string url;
    std::map<std::string,std::string> headers;
    std::set<std::string> allowedEnvVars;
    bool permitted=true;
};
HttpHook parseHttpHook(const ii::json::Object&,const ii::json::Object& settings);
void validateHttpHookSettings(const ii::json::Object&);
struct HttpHookResult {int status=0;std::string body;};
HttpHookResult postHttpHook(const HttpHook&,const std::string&,const CommandHookOptions&,
    int timeoutMs,const CancellationToken&,const std::function<void()>& started);
// Same direct-network ranges as the reference, including IPv4-mapped IPv6.
bool blockedHookAddress(const ii::network::IpAddress&);
}
