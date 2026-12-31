#include <iiSDKCore/Core/Text/Uri.h>
#include <iiSDKCore/Process/Process.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <memory>
#include <AgentFiles.h>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/McpConnections.h>
#include <iiMultimodalAgent/mcp/HttpClient.h>
#include <iiMultimodalAgent/mcp/LocalApplications.h>
#include <chrono>
#include <condition_variable>
#include <climits>
#include <mutex>
#include <optional>
#include <thread>

namespace iiMultimodalAgent::agent {
namespace {
using Clock = std::chrono::steady_clock;
void require(bool condition, const char* message) {
    if (!condition) throw Error(ErrorCode::InvalidArgument, std::string(message));
}
std::string string(const ii::json::Item& value) {
    require(value.is_text(), "MCP configuration requires a string");
    const auto text = value.text();
    require(text.size() <= 65536 && !text.contains('\0'), "Invalid MCP configuration string");
    return text;
}
bool flag(const ii::json::Object& object, const char* key) {
    require(!object.contains(key) || object[key].is_boolean(), "MCP configuration requires a boolean");
    return object[key].flag();
}
std::optional<int> timeout(const ii::json::Object& object, const char* key) {
    if (!object.contains(key)) return {};
    const auto value = object.field(key);
    const auto integer = value.integer();
    require(value.is_number() && integer > 0 && integer <= INT_MAX
        && value.number() == double(integer), "MCP timeout must be a positive 32-bit integer in milliseconds");
    return int(integer);
}
std::string expand(const ii::json::Item& value, const ii::process::Environment& environment) {
    const auto input = string(value);
    static const agent_text::Pattern expression(R"(\$\{([A-Za-z_][A-Za-z0-9_]*)(?::-([^}]*))?\})");
    auto matches = expression.scan(input); std::string output; std::ptrdiff_t offset = 0;
    while (matches.hasNext()) {
        const auto match = matches.next(); output += input.substr(offset, match.start() - offset);
        require(environment.contains(match.group(1)) || match.start(2)>=0, "MCP configuration environment variable is missing");
        output += environment.contains(match.group(1)) ? environment.at(match.group(1)) : match.group(2);
        require(output.size() <= 65536, "Expanded MCP configuration string is too large");
        offset = match.end();
    }
    output += input.substr(offset);
    require(output.size() <= 65536 && !output.contains('\0'), "Invalid expanded MCP configuration string");
    return output;
}
struct Config {
    std::string name, type, command, cwd, appId;
    std::string applicationInstance;
    std::vector<std::string> args;
    ii::process::Environment environment;
    std::string endpoint;
    std::map<std::string, std::string> headers;
    bool disabled = false, alwaysLoad = false;
    std::optional<int> initializeTimeoutMs, requestTimeoutMs;
    std::string fingerprint;
};
std::map<std::string, Config> readConfigs(const McpConnectionOptions& options) {
    ii::json::Object merged = options.inlineServers;
    require(ii::json::serialize(merged).size() <= 1024*1024 && merged.size() <= options.maxServers,
        "Inline MCP configuration exceeds limit");
    require(options.configFiles.size() <= 64, "Too many MCP configuration files");
    for (const auto& name : options.configFiles) {
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(options.workingDirectory).join(name)).absolute());
        require(agent_files::openRead(file,filePathForIO), "Cannot read MCP configuration file");
        const auto bytes = agent_files::read(file,1024 * 1024 + 1);
        require(!file.failed() && bytes.size() <= 1024 * 1024, "MCP configuration exceeds 1 MiB or could not be read");
        const auto document = ii::json::read_document(bytes).value_or(ii::json::Item{});
        require(document.is_object()
            && document.object()["mcpServers"].is_object(), "MCP configuration requires a mcpServers object");
        const auto servers = document.object()["mcpServers"].object();
        for (auto it = servers.begin(); it != servers.end(); ++it) merged[it->first] = it->second;
        require(merged.size() <= options.maxServers, "Too many configured MCP servers");
    }
    std::map<std::string, Config> configs;
    for (auto it = merged.begin(); it != merged.end(); ++it) {
        require(!ii::core::trim_ascii(it->first).empty() && it->first.size() <= 128
            && !agent_text::Pattern("[\\x{0}-\\x{1f}\\x{7f}]").search(it->first).matched(), "Invalid MCP server name");
        require(it->second.is_object(), "MCP server definition must be an object");
        const auto object = it->second.object(); Config c; c.name = it->first;
        auto variables = options.environment;
        const auto extra = agent_text::lookup(options.serverVariables,c.name);
        require(extra.size() <= 256, "Too many MCP interpolation variables");
        for(auto v=extra.begin();v!=extra.end();++v) {
            require(agent_text::Pattern(R"(\A[A-Za-z_][A-Za-z0-9_]*\z)").search(v->first).matched()
                && v->second.size()<=65536 && !v->second.contains('\0'), "Invalid MCP interpolation variable");
            variables.insert_or_assign(v->first,v->second);
        }
        c.disabled = flag(object, "disabled"); c.alwaysLoad = flag(object, "alwaysLoad");
        c.initializeTimeoutMs = timeout(object, "initializeTimeoutMs");
        c.requestTimeoutMs = timeout(object, "requestTimeoutMs");
        if (object.contains("appId")) { c.appId = string(object["appId"]); require(c.appId.size() <= 256, "MCP app ID is too long"); }
        if (c.disabled) { configs.emplace(c.name, std::move(c)); continue; }
        c.type = object.contains("type") ? string(object["type"]) : "stdio";
        if (c.type == "streamable-http") c.type = "http";
        require(c.type == "stdio" || c.type == "http", "Unsupported MCP transport; use stdio or http");
        c.environment = options.environment;
        c.cwd = object.contains("cwd") ? iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(options.workingDirectory).join(expand(object["cwd"], variables))).absolute() : options.workingDirectory;
        require(iiFileProvider::fsio::PathInfo(c.cwd).directory(), "MCP working directory does not exist");
        if (c.type == "stdio") {
            require(!object.contains("url") && !object.contains("headers"), "Stdio MCP configuration cannot contain HTTP fields");
            c.command = expand(object["command"], variables);
            require(!ii::core::trim_ascii(c.command).empty(), "MCP command is empty");
            require(!object.contains("args") || object["args"].is_array(), "MCP arguments must be an array");
            const auto args = object["args"].array(); require(args.size() <= 256, "Too many MCP arguments");
            for (const auto& arg : args) c.args.push_back(expand(arg, variables));
            require(!object.contains("env") || object["env"].is_object(), "MCP environment must be an object");
            const auto env = object["env"].object(); require(env.size() <= 256, "Too many MCP environment entries");
            for (auto v = env.begin(); v != env.end(); ++v) {
                require(agent_text::Pattern(agent_text::anchor("[A-Za-z_][A-Za-z0-9_]*")).search(v->first).matched(), "Invalid MCP environment variable name");
                c.environment.insert_or_assign(v->first, expand(v->second, variables));
            }
        } else {
            require(!object.contains("command") && !object.contains("args") && !object.contains("env"), "HTTP MCP configuration cannot contain stdio fields");
            c.endpoint=expand(object["url"],variables);
            const auto endpoint=ii::core::parse_uri(c.endpoint);
            require(endpoint&&(endpoint->scheme=="https"||endpoint->scheme=="http")&&!endpoint->host.empty()&&!endpoint->fragment,"Invalid MCP HTTP endpoint");
            require(!object.contains("headers") || object["headers"].is_object(), "MCP headers must be an object");
            const auto headers = object["headers"].object(); require(headers.size() <= 128, "Too many MCP headers");
            for (auto h = headers.begin(); h != headers.end(); ++h) {
                const auto key = ii::core::ascii_lower(h->first); const auto value = expand(h->second, variables);
                require(agent_text::Pattern(agent_text::anchor("[!#$%&'*+.^_`|~0-9A-Za-z-]+")).search(h->first).matched()
                    && !agent_text::Pattern("[\\x{0}-\\x{1f}\\x{7f}]").search(value).matched()
                    && ii::core::valid_utf8(value) && !c.headers.contains(key), "Invalid MCP HTTP header");
                c.headers[key] = value;
            }
        }
        // Hash expanded effective values; no configuration/credential is published.
        ii::json::Object environment;for(const auto& [name,value]:c.environment)environment.set(name,value);
        ii::json::Object effective{{"source", object}, {"command", c.command}, {"args", ii::json::string_array(c.args)},
            {"cwd", c.cwd}, {"environment", environment}, {"url", c.endpoint}};
        ii::json::Object headers; for (auto h = c.headers.begin(); h != c.headers.end(); ++h) headers[std::string(h->first)] = std::string(h->second);
        effective["headers"] = headers;
        c.fingerprint = ii::core::decode_hex(iiFileProvider::native::sha256(ii::json::serialize(effective))).value();
        configs.emplace(c.name, std::move(c));
    }
    return configs;
}
}
class McpConnections::Impl {
public:
    struct Entry {
        Config config;
        std::shared_ptr<mcp::Client> client;
        std::string connectionId, state = "pending";
        std::vector<Tool> tools;
        std::uint64_t generation = 0;
        std::uint64_t toolsRevision = 0;
        bool dirty = true;
        ErrorCode error = ErrorCode::None;
        int httpStatus = 0;
        std::string errorPhase;
        std::int64_t errorElapsedMs = 0;
        ii::json::Object requestTimeout;
        Clock::time_point retryAt{};
    };
    std::shared_ptr<ToolRegistry> registry;
    McpConnectionOptions options;
    std::mutex operation, stoppingMutex;
    mutable std::mutex stateMutex;
    std::condition_variable wake;
    std::thread worker;
    std::atomic_bool stopping = false;
    std::map<std::string, Entry> entries;
    std::map<std::string, Config> configured;
    ErrorCode applicationDiscoveryError = ErrorCode::None;
    std::vector<std::string> ownedNames;
    ii::json::Array statuses;
    std::map<std::string, std::shared_ptr<mcp::Client>> clients;
    std::vector<ii::json::Object> notifications;
    std::ptrdiff_t notificationBytes = 0;

    Impl(std::shared_ptr<ToolRegistry> r, McpConnectionOptions o) : registry(std::move(r)), options(std::move(o)) {
        require(bool(registry) && options.maxServers >= 1 && options.maxServers <= 256
            && options.refreshIntervalMs >= 0 && options.refreshIntervalMs <= 60000
            && options.retryDelayMs >= 1 && options.retryDelayMs <= 3600000
            && options.limits.maxNotificationCount >= 1 && options.limits.maxQueuedBytes >= 1, "Invalid MCP connection manager options");
        options.workingDirectory = iiFileProvider::fsio::PathInfo(options.workingDirectory).canonical();
        require(iiFileProvider::fsio::PathInfo(options.workingDirectory).directory(), "MCP workspace must be an existing directory");
        require(options.localApplicationsDirectory.empty()
            || (iiFileProvider::fsio::path(options.localApplicationsDirectory).is_absolute() && !options.localApplicationsDirectory.contains('\0')),
            "Local application registry must be an absolute directory");
    }
    void enqueue(ii::json::Object notification) {
        const auto size = ii::json::serialize(notification).size();
        std::lock_guard lock(stateMutex);
        if (size > options.limits.maxQueuedBytes) return;
        while (!notifications.empty() && (notifications.size() >= options.limits.maxNotificationCount
            || notificationBytes + size > options.limits.maxQueuedBytes))
            {notificationBytes-=ii::json::serialize(notifications.front()).size();notifications.erase(notifications.begin());}
        notifications.push_back(std::move(notification)); notificationBytes += size;
    }
    std::shared_ptr<mcp::Client> connect(const Config& c) {
        auto clientOptions = options.clientOptions ? options.clientOptions(c.name) : mcp::ClientOptions{};
        auto limits = options.limits;
        if (c.initializeTimeoutMs) limits.initializeTimeoutMs = *c.initializeTimeoutMs;
        if (c.requestTimeoutMs) limits.requestTimeoutMs = *c.requestTimeoutMs;
        if (c.type == "stdio") {
            mcp::StdioOptions o; static_cast<mcp::ClientLimits&>(o) = limits;
            o.program = c.command; o.arguments = c.args; o.environment = c.environment; o.workingDirectory = c.cwd;
            return std::make_shared<mcp::StdioClient>(std::move(o), std::move(clientOptions));
        }
        mcp::HttpOptions o; static_cast<mcp::ClientLimits&>(o) = limits;
        o.endpoint = c.endpoint; o.headers = c.headers; o.allowInsecureHttp = options.allowInsecureHttp;
        const auto authorization = agent_text::extract(o.headers,"authorization");
        if (!authorization.empty()) {
            require(ii::core::ascii_lower(authorization.substr(0,7)) == "bearer " && !ii::core::trim_ascii(authorization.substr(7)).empty(),
                "Configured MCP Authorization must use Bearer authentication");
            o.bearerToken = [credential = authorization.substr(7)] { return credential; };
        }
        if (options.bearerToken && c.applicationInstance.empty())
            o.bearerToken = [callback = options.bearerToken, name = c.name] { return callback(name); };
        return std::make_shared<mcp::HttpClient>(std::move(o), std::move(clientOptions));
    }
    void update(Entry& entry, const CancellationToken& cancellation, bool force) {
        if (entry.config.disabled) { entry.state = "disabled"; entry.tools.clear(); return; }
        if (entry.client) {
            for (const auto& notification : entry.client->takeNotifications()) {
                if (notification["method"] == "notifications/tools/list_changed") {
                    entry.dirty = true;
                    // Keep invalidation if this refresh is cancelled before publish.
                    const auto old = entries.find(entry.config.name);
                    if (old != entries.end() && old->second.client == entry.client) old->second.dirty = true;
                }
                enqueue({{"server", entry.config.name}, {"notification", notification}});
            }
            if (!entry.client->isConnected()) {
                entry.tools.clear(); entry.dirty = true;
                if (!entry.client->isClosed()) { entry.state = "reconnecting"; return; }
            }
        }
        if (!force && Clock::now() < entry.retryAt) return;
        std::string phase = "connect";
        auto phaseStarted = Clock::now();
        ii::json::Object requestTimeout;
        try {
            cancellation.throwIfCancelled();
            if (!entry.client || entry.client->isClosed()) {
                entry.client = connect(entry.config); entry.connectionId = iiLocalLLM::detail::requestId();
                entry.dirty = true;
            }
            if (force || entry.dirty || entry.generation != entry.client->connectionGeneration()) {
                phase = "discover_tools"; phaseStarted = Clock::now();
                std::vector<Tool> tools;
                const auto generation = entry.client->connectionGeneration();
                if (entry.client->serverCapabilities().contains("tools"))
                    tools = mcpTools(entry.client, {entry.config.name, entry.config.appId, options.trustAnnotations,
                        options.normalizedNameServers.contains(entry.config.name)}, cancellation);
                if (generation != entry.client->connectionGeneration() || !entry.client->isConnected())
                    throw Error(ErrorCode::RuntimeFailure, "MCP session changed during discovery");
                for (auto& tool : tools) {
                    tool.definition.deferred = options.deferTools && !entry.config.alwaysLoad;
                    tool.definition.metadata["connection_id"] = entry.connectionId;
                    tool.definition.metadata["connection_generation"] = std::to_string(generation);
                    if (!entry.config.applicationInstance.empty()) {
                        tool.definition.metadata["application_instance"] = entry.config.applicationInstance;
                        tool.definition.metadata["discovery_source"] = "local_application";
                    }
                }
                entry.tools = std::move(tools); entry.generation = generation; entry.dirty = false; ++entry.toolsRevision;
            }
            entry.state = "ready"; entry.error = ErrorCode::None; entry.httpStatus = 0; entry.retryAt = {};
            entry.errorPhase.clear(); entry.errorElapsedMs = 0; entry.requestTimeout = {};
        } catch (const Error& error) {
            if (error.code() == ErrorCode::Cancelled) throw;
            entry.error = error.code(); entry.httpStatus = 0;
            if (const auto* http = dynamic_cast<const mcp::HttpError*>(&error)) entry.httpStatus = http->statusCode();
            if (const auto* timeout = dynamic_cast<const mcp::RequestTimeoutError*>(&error))
                requestTimeout = {{"method", timeout->method()}, {"timeout_ms", timeout->timeoutMs()},
                    {"elapsed_ms", timeout->elapsedMs()}, {"submitted", timeout->submitted()}};
        } catch (...) { entry.error = ErrorCode::RuntimeFailure; entry.httpStatus = 0; }
        if (entry.error != ErrorCode::None) {
            entry.errorPhase = phase;
            entry.errorElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - phaseStarted).count();
            entry.requestTimeout = std::move(requestTimeout);
            entry.state = "failed"; entry.dirty = true; entry.tools.clear();
            entry.retryAt = Clock::now() + std::chrono::milliseconds(options.retryDelayMs);
        }
    }
    void publish(std::map<std::string, Entry> next) {
        std::vector<Tool> tools; std::vector<std::string> names; ii::json::Array status;
        std::map<std::string, std::shared_ptr<mcp::Client>> nextClients;
        for (const auto& [name, entry] : next) {
            tools.append_range(entry.tools); for (const auto& t : entry.tools) names.push_back(t.definition.name);
            ii::json::Object item{{"name", name}, {"transport", entry.config.type}, {"state", entry.state},
                {"tool_count", entry.tools.size()}, {"deferred", options.deferTools && !entry.config.alwaysLoad},
                {"generation", std::to_string(entry.generation)}};
            if (!entry.config.appId.empty()) item["app_id"] = entry.config.appId;
            item["source"] = entry.config.applicationInstance.empty() ? "configuration" : "local_application";
            if (entry.error != ErrorCode::None) {
                item["error_code"] = enumName(entry.error);
                item["error_phase"] = entry.errorPhase;
                item["error_elapsed_ms"] = entry.errorElapsedMs;
                if (!entry.requestTimeout.empty()) item["request_timeout"] = entry.requestTimeout;
            }
            if (entry.httpStatus) item["http_status"] = entry.httpStatus;
            status.push_back(item);
            if (entry.client) nextClients[name] = entry.client;
        }
        bool changed = next.size() != entries.size();
        for (const auto& [name, entry] : next) {
            const auto old = entries.find(name);
            changed |= old == entries.end() || old->second.client != entry.client
                || old->second.toolsRevision != entry.toolsRevision || old->second.tools.size() != entry.tools.size();
        }
        if (changed) registry->replace(ownedNames, std::move(tools));
        ownedNames = std::move(names);
        auto old = std::move(entries); entries = std::move(next);
        {
            std::lock_guard lock(stateMutex); statuses = std::move(status); clients.swap(nextClients);
        }
        // Network shutdown/destructors stay outside the registry and state locks.
        for (const auto& [name, entry] : old) {
            const auto found = entries.find(name);
            if (entry.client && (found == entries.end() || found->second.client != entry.client)) entry.client->close();
        }
    }
    void refresh(bool reload, CancellationToken cancellation) {
        std::lock_guard lock(operation);
        {
            std::lock_guard stateLock(stateMutex);
            if (stopping) throw Error(ErrorCode::ShuttingDown, "MCP connections are closed");
        }
        cancellation.throwIfCancelled();
        const auto authorized = reload ? readConfigs(options) : configured;
        auto configs = authorized;
        if (!options.localApplicationsDirectory.empty()) {
            const auto discovered = mcp::discoverLocalApplications(options.localApplicationsDirectory, options.maxServers);
            if (discovered.error != applicationDiscoveryError) {
                applicationDiscoveryError = discovered.error;
                enqueue({{"method", "iilocal/apps/discovery_state"}, {"error_code", enumName(discovered.error)}});
            }
            for (const auto& application : discovered.applications) {
                if (configs.contains(application.serverName) || configs.size() >= static_cast<size_t>(options.maxServers)) continue;
                Config config; config.name = application.serverName; config.type = "http";
                config.appId = application.application.id; config.applicationInstance = application.instanceId;
                config.endpoint = application.endpoint; config.cwd = options.workingDirectory;
                config.headers["authorization"] = "Bearer " + application.bearerToken;
                config.fingerprint = ii::core::decode_hex(iiFileProvider::native::sha256(ii::json::serialize(ii::json::Object{
                    {"instance", config.applicationInstance}, {"app_id", config.appId},
                    {"url", config.endpoint}, {"token", std::string(application.bearerToken)},
                    {"name", application.application.name}, {"version", application.application.version}
                }))).value();
                configs.emplace(config.name, std::move(config));
            }
        }
        std::map<std::string, Entry> next;
        for (const auto& [name, config] : configs) {
            const auto old = entries.find(name);
            if (old != entries.end() && old->second.config.disabled == config.disabled
                && old->second.config.fingerprint == config.fingerprint) {
                next[name] = old->second; next[name].config = config;
            }
            else { Entry entry; entry.config = config; next.emplace(name, std::move(entry)); }
        }
        for (auto& [name, entry] : next) {
            if (stopping) throw Error(ErrorCode::ShuttingDown, "MCP connections are closed");
            cancellation.throwIfCancelled(); update(entry, cancellation, reload);
        }
        cancellation.throwIfCancelled();
        if (stopping) throw Error(ErrorCode::ShuttingDown, "MCP connections are closed");
        publish(std::move(next));
        configured = authorized;
    }
    void start() {
        if (!options.refreshIntervalMs) return;
        worker = std::thread([this] {
            while (!stopping) {
                std::unique_lock lock(stateMutex);
                if (wake.wait_for(lock, std::chrono::milliseconds(options.refreshIntervalMs), [this] { return stopping.load(); })) break;
                lock.unlock();
                try { refresh(false, {}); }
                catch (const Error& error) {
                    if (!stopping) enqueue({{"method", "iilocal/mcp/refresh_error"}, {"error_code", enumName(error.code())}});
                } catch (...) {
                    if (!stopping) enqueue({{"method", "iilocal/mcp/refresh_error"}, {"error_code", "RuntimeFailure"}});
                }
            }
        });
    }
    void close() {
        std::lock_guard stopLock(stoppingMutex);
        std::map<std::string, std::shared_ptr<mcp::Client>> closing;
        { std::lock_guard lock(stateMutex); stopping = true; closing = clients; }
        wake.notify_all();
        // Interrupt our clients, never cancel the host's potentially shared token.
        // New unpublished clients remain bounded by the initialization deadline.
        for (const auto& [name, client] : closing) client->close();
        if (worker.joinable()) worker.join();
        std::lock_guard lock(operation);
        registry->replace(ownedNames, {}); ownedNames.clear();
        auto old = std::move(entries);
        { std::lock_guard stateLock(stateMutex); clients.clear(); statuses = {}; }
        for (const auto& [name, entry] : old) if (entry.client) entry.client->close();
    }
};
McpConnections::McpConnections(std::shared_ptr<ToolRegistry> registry, McpConnectionOptions options)
    : d(std::make_unique<Impl>(std::move(registry), std::move(options))) { d->refresh(true, {}); d->start(); }
McpConnections::~McpConnections() { close(); }
void McpConnections::reload(CancellationToken token) { d->refresh(true, std::move(token)); }
void McpConnections::refresh(CancellationToken token) { d->refresh(false, std::move(token)); }
ii::json::Array McpConnections::status() const { std::lock_guard lock(d->stateMutex); return d->statuses; }
std::vector<ii::json::Object> McpConnections::takeNotifications() {
    std::lock_guard lock(d->stateMutex); std::vector<ii::json::Object> result; result.swap(d->notifications); d->notificationBytes = 0; return result;
}
std::shared_ptr<mcp::Client> McpConnections::client(const std::string& name) const {
    std::lock_guard lock(d->stateMutex); const auto it = d->clients.find(name);
    if (it == d->clients.end()) throw Error(ErrorCode::NotFound, "MCP server is not connected");
    return it->second;
}
void McpConnections::close() { d->close(); }
}
