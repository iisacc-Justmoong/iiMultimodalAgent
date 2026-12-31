#pragma once

#include <iiNetwork/Http.h>

#include <iiNetwork/Security.h>

#include <iiSDKCore/Process/Process.h>

#include <iiJson/Document.h>
#include <string>
#include <memory>

#include <iiMultimodalAgent/agent/Tools.h>
#include <iiMultimodalAgent/agent/AsyncHooks.h>

namespace iiMultimodalAgent::agent {
struct CommandHookOptions {
    std::string workingDirectory;
    ii::process::Environment environment = ii::process::current_environment().value_or(ii::process::Environment{});
    int timeoutMs = 600000;
    int maxHooks = 128;
    int maxConcurrentProcesses = 4;
    int maxInputBytes = 1024 * 1024;
    int maxOutputBytes = 1024 * 1024;
    int maxOnceEntries = 32768;
    ii::network::TlsPolicy httpSslConfiguration;
    // nullopt reads captured HTTPS_PROXY/HTTP_PROXY and NO_PROXY. An explicit
    // ProxyType::disabled disables proxies; a host proxy delegates destination DNS/policy.
    std::optional<ii::network::HttpProxy> httpProxy;
    int maxModelTokens = 1024;
    int maxAsyncRecords = 128;
};
// Explicit host configuration, frozen at construction. Supports command, HTTP
// and prompt/agent hooks. Commands receive JSON on stdin, HTTP endpoints a POST;
// model hooks use bounded host inference with an isolated decision schema.
// Model data is never substituted into commands, URLs or header templates.
class IIMULTIMODALAGENT_EXPORT CommandHooks {
public:
    CommandHooks(ii::json::Object settings, CommandHookOptions);
    Hook callback() const;
    ii::json::Object describe() const; // Event/matcher metadata; no commands, prompts or environment values.
    ii::json::Array asyncResults(const std::string& sessionId = {}, bool consume = false) const;
    void close(); // Stop/join this configuration's command workers; affects all copies/callbacks.
private:
    class Impl;
    std::shared_ptr<Impl> d;
};
}
