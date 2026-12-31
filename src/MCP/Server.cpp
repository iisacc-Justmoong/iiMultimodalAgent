#include <AgentWorkers.h>
#include <AgentText.h>
#include <cmath>
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdint>
#include <memory>
#include <RequestId.h>
#include <iiMultimodalAgent/mcp/Server.h>
#include <iiMultimodalAgent/mcp/Protocol.h>
#include <iiMultimodalAgent/mcp/BatchReplies.h>
#include <chrono>
#include <algorithm>
#include <climits>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace iiMultimodalAgent::mcp {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using namespace detail;
std::string uuid() { return iiLocalLLM::detail::requestId(); }
void rpcRequire(bool value, std::string message, int code = -32602) { if (!value) throw RpcError(code, message); }
std::string listField(const std::string& method) {
    if (method == "tools/list") return "tools";
    if (method == "resources/list") return "resources";
    if (method == "resources/templates/list") return "resourceTemplates";
    if (method == "prompts/list") return "prompts";
    return {};
}
void validateResult(const std::string& method, const ii::json::Object& result) {
    if (method == "tools/call") {
        require(result["content"].is_array() && (!result.contains("isError") || result["isError"].is_boolean())
            && (!result.contains("structuredContent") || result["structuredContent"].is_object())
            && (!result.contains("_meta") || result["_meta"].is_object()), "Invalid MCP tool handler result");
        for (const auto& block : result["content"].array()) validateContent(block);
    } else if (method == "resources/read") {
        require(result["contents"].is_array(), "Invalid MCP resource handler result");
        for (const auto& value : result["contents"].array()) {
            const auto block = value.object();
            require(block["uri"].is_text() && (block["text"].is_text() != block["blob"].is_text()), "Invalid MCP resource contents");
        }
    } else if (method == "prompts/get") {
        require(result["messages"].is_array(), "Invalid MCP prompt handler result");
        for (const auto& value : result["messages"].array()) {
            const auto message = value.object();
            require(message["role"] == "user" || message["role"] == "assistant", "Invalid MCP prompt role");
            validateContent(message["content"]);
        }
    }
}
ii::json::Item legacyContent(ii::json::Item value) {
    if (value.object()["type"] != "resource_link") return value;
    return ii::json::Object{{"type", "text"}, {"text", std::string(ii::json::serialize(value.object()))}};
}
ii::json::Object legacyResult(const std::string& method, ii::json::Object result) {
    if (method == "tools/call") {
        auto content = result["content"].array();
        for (std::ptrdiff_t i = 0; i < content.size(); ++i) content[i] = legacyContent(content[i]);
        if (result.contains("structuredContent")) {
            const auto serialized = std::string(ii::json::serialize(result["structuredContent"].object()));
            bool included = false;
            for (const auto& value : content) {
                const auto block = value.object();
                if (block["type"] != "text") continue;
                const auto parsed = ii::json::read_document(block["text"].text()).value_or(ii::json::Item{});
                if (parsed.is_object() && parsed.object() == result["structuredContent"].object()) included = true;
            }
            if (!included) content.push_back(ii::json::Object{{"type", "text"}, {"text", serialized}});
            result.erase("structuredContent");
        }
        result["content"] = content;
    } else if (method == "tools/list") {
        auto tools = result["tools"].array();
        for (std::ptrdiff_t i = 0; i < tools.size(); ++i) { auto tool = tools[i].object(); tool.erase("outputSchema"); tools[i] = tool; }
        result["tools"] = tools;
    } else if (method == "prompts/get") {
        auto messages = result["messages"].array();
        for (std::ptrdiff_t i = 0; i < messages.size(); ++i) { auto m = messages[i].object(); m["content"] = legacyContent(m["content"]); messages[i] = m; }
        result["messages"] = messages;
    }
    return result;
}
}
class ServerSession::Impl : public std::enable_shared_from_this<Impl> {
public:
    struct Job {
        ii::json::Item id, progressToken;
        std::string key, method, channel;
        ii::json::Object params;
        CancellationToken cancellation;
        Clock::time_point deadline;
        bool responded = false;
        bool control = false;
        double lastProgress = -1;
    };
    struct Reverse {
        ii::json::Item id;
        bool done = false;
        ii::json::Object result;
        std::exception_ptr error;
    };
    struct Page {
        std::string method;
        ii::json::Array items;
        int offset = 0;
        std::ptrdiff_t bytes = 0;
        Clock::time_point expires;
    };
    ServerOptions options;
    const std::string sessionId = uuid();
    mutable std::mutex mutex;
    std::mutex joining;
    std::mutex receiving;
    std::condition_variable changed;
    work::Workers workers, controlWorkers;
    std::thread timer;
    bool closed = false, notifiedClosed = false;
    int phase = 0; // new, initialize response sent, initialized
    Clock::time_point initializationDeadline;
    std::string version;
    ii::json::Object info, clientCaps, capabilities;
    std::exception_ptr failure;
    std::set<std::string> seenIds, subscriptions;
    std::map<std::string, std::shared_ptr<Job>> jobs;
    std::map<std::string, std::shared_ptr<Reverse>> reverse;
    std::map<std::string, Page> pages;
    std::vector<ServerFrame> outgoing;
    std::vector<ii::json::Object> notifications;
    BatchReplies batches;
    std::ptrdiff_t outgoingBytes = 0, notificationBytes = 0, pageBytes = 0;

    explicit Impl(ServerOptions o) : options(std::move(o)), batches(int(std::min<std::int64_t>(1000000,
        std::int64_t(options.maxNotifications) + options.maxConcurrentRequests + options.maxQueuedRequests
        + options.maxConcurrentControlRequests + options.maxQueuedControlRequests)), options.maxQueuedBytes, options.maxMessageBytes) {
        require(options.initializeTimeoutMs > 0 && options.requestTimeoutMs > 0
            && options.maxConcurrentRequests > 0 && options.maxQueuedRequests >= 0
            && options.maxConcurrentRequests <= 1024 && options.maxQueuedRequests <= 100000
            && options.maxReverseRequests > 0 && options.maxMessageBytes >= 1024
            && options.maxQueuedBytes >= options.maxMessageBytes && options.maxNotifications > 0
            && options.maxRequestsPerSession > 0 && options.listPageSize > 0
            && options.maxListItems > 0 && options.maxListSnapshots > 0 && options.cursorTimeoutMs > 0,
            "Invalid MCP server limits", ErrorCode::InvalidArgument);
        require(options.maxConcurrentControlRequests>=1&&options.maxConcurrentControlRequests<=16
            &&options.maxQueuedControlRequests>=0&&options.maxQueuedControlRequests<=10000,"Invalid MCP control limits",ErrorCode::InvalidArgument);
        require(options.implementation["name"].is_text() && !options.implementation["name"].text().empty()
            && options.implementation["version"].is_text(), "Invalid MCP server implementation", ErrorCode::InvalidArgument);
        require(!options.protocolVersions.empty(), "No MCP server protocol versions", ErrorCode::InvalidArgument);
        for (const auto& v : options.protocolVersions)
            require(std::set<std::string>{"2025-11-25", "2025-06-18", "2025-03-26"}.contains(v), "Unsupported MCP server protocol version", ErrorCode::InvalidArgument);
        for (const auto& [name, handler] : options.handlers)
            require(handler && !name.empty() && name != "initialize" && name != "ping"
                && !name.starts_with("notifications/") && !name.starts_with("tasks/") && listField(name).empty(),
                "Invalid or reserved MCP server handler", ErrorCode::InvalidArgument);
        for (const auto& [name, handler] : options.lists)
            require(handler && !listField(name).empty(), "Invalid MCP list handler", ErrorCode::InvalidArgument);
        for(const auto& [name,handler]:options.controlHandlers)
            require(handler&&!name.empty()&&!options.handlers.contains(name)&&name!="initialize"&&name!="ping"
                &&!std::set<std::string>{"notifications","tasks","tools","resources","prompts"}.contains(agent_text::segment(name,'/',0)),
                "Invalid, duplicate or reserved MCP control handler",ErrorCode::InvalidArgument);
        if(!options.experimentalCapabilities.empty())capabilities["experimental"]=options.experimentalCapabilities;
        if (options.lists.contains("tools/list") || options.handlers.contains("tools/call")) {
            require(options.lists.contains("tools/list") && options.handlers.contains("tools/call"), "MCP tools require list and call handlers", ErrorCode::InvalidArgument);
            capabilities["tools"] = ii::json::Object{{"listChanged", true}};
        }
        if (options.lists.contains("resources/list") || options.lists.contains("resources/templates/list") || options.handlers.contains("resources/read")) {
            require(options.handlers.contains("resources/read"), "MCP resources require a read handler", ErrorCode::InvalidArgument);
            capabilities["resources"] = ii::json::Object{{"listChanged", true}, {"subscribe", options.handlers.contains("resources/subscribe")}};
        }
        if (options.lists.contains("prompts/list") || options.handlers.contains("prompts/get")) {
            require(options.lists.contains("prompts/list") && options.handlers.contains("prompts/get"), "MCP prompts require list and get handlers", ErrorCode::InvalidArgument);
            capabilities["prompts"] = ii::json::Object{{"listChanged", true}};
        }
        require(!options.handlers.contains("resources/subscribe") || capabilities.contains("resources"), "Cannot subscribe without resources", ErrorCode::InvalidArgument);
        workers.emplace(work::limits(options.maxConcurrentRequests,options.maxQueuedRequests));
        controlWorkers.emplace(work::limits(options.maxConcurrentControlRequests,options.maxQueuedControlRequests));
        initializationDeadline = Clock::now() + std::chrono::milliseconds(options.initializeTimeoutMs);
    }
    void emitFrameLocked(const ii::json::Item& message, const std::string& channel = {}) {
        const auto size = encodeValue(message, options.maxMessageBytes).size() + channel.size() * 2;
        require(outgoingBytes + size <= options.maxQueuedBytes, "MCP server output queue is full", ErrorCode::QueueFull);
        outgoing.push_back({message, channel}); outgoingBytes += size; changed.notify_all();
    }
    void emitLocked(const ii::json::Object& message, const std::string& channel = {}) {
        if (const auto frame = batches.response(message)) emitFrameLocked(*frame, channel);
    }
    void stopLocked(std::exception_ptr error = {}) {
        if (closed) return;
        closed = true; failure = error;
        for (const auto& [id, job] : jobs) job->cancellation.cancel();
        for (const auto& [id, pending] : reverse) {
            pending->done = true;
            pending->error = std::make_exception_ptr(Error(ErrorCode::ShuttingDown, "MCP server connection closed"));
        }
        pages.clear(); pageBytes = 0; batches.clear();
        changed.notify_all();
    }
    void safeEmitLocked(const ii::json::Object& message, const std::string& channel = {}) {
        try { emitLocked(message, channel); } catch (...) { stopLocked(std::current_exception()); }
    }
    void tick() {
        std::unique_lock lock(mutex);
        while (!closed) {
            const auto now = Clock::now();
            if (phase != 2 && now >= initializationDeadline) {
                stopLocked(std::make_exception_ptr(Error(ErrorCode::Timeout, "MCP server initialization timed out"))); break;
            }
            for (const auto& [id, job] : jobs) if (!job->responded && !job->cancellation.isCancelled() && now >= job->deadline) {
                job->responded = true; job->cancellation.cancel();
                safeEmitLocked(rpcError(job->id, -32000, "MCP server request timed out"), job->channel);
            }
            for (auto it = pages.begin(); it != pages.end();) {
                if (it->second.expires <= now) { pageBytes -= it->second.bytes; it = pages.erase(it); }
                else ++it;
            }
            changed.wait_for(lock, 10ms, [&] { return closed; });
        }
    }
    void progress(const std::shared_ptr<Job>& job, ii::json::Object params) {
        std::lock_guard lock(mutex); job->cancellation.throwIfCancelled();
        require(!closed && jobs.contains(job->key), "MCP request already finished", ErrorCode::Cancelled);
        if (job->progressToken.missing()) return;
        const auto progress = params["progress"].number(-1);
        require(params["progress"].is_number() && std::isfinite(progress) && progress >= 0 && progress > job->lastProgress
            && (!params.contains("total") || (params["total"].is_number() && std::isfinite(params["total"].number()) && params["total"].number() >= progress))
            && (!params.contains("message") || params["message"].is_text()), "Invalid MCP progress update", ErrorCode::InvalidArgument);
        job->lastProgress = progress; params["progressToken"] = job->progressToken;
        try { emitLocked(notification("notifications/progress", params), job->channel); }
        catch (...) { stopLocked(std::current_exception()); throw; }
    }
    ii::json::Object requestClient(const std::shared_ptr<Job>& parent, std::string method, ii::json::Object params, int timeout) {
        require(timeout >= 0, "Invalid reverse request timeout", ErrorCode::InvalidArgument);
        auto pending = std::make_shared<Reverse>(); pending->id = "server-" + uuid();
        const auto pendingKey = key(pending->id);
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeout ? timeout : options.requestTimeoutMs);
        std::unique_lock lock(mutex);
        parent->cancellation.throwIfCancelled();
        require(!closed && phase == 2 && jobs.contains(parent->key), "Reverse RPC requires a live parent request", ErrorCode::ShuttingDown);
        const auto cap = method == "roots/list" ? "roots" : method == "sampling/createMessage" ? "sampling"
            : method == "elicitation/create" ? "elicitation" : "";
        rpcRequire(method == "ping" || (std::string(cap).size() && clientCaps[cap].is_object()), "Client capability was not negotiated", -32601);
        rpcRequire(!params.contains("task") && !(version == "2025-03-26" && method == "elicitation/create"), "Reverse RPC is unsupported by this protocol version", -32601);
        require(reverse.size() < size_t(options.maxReverseRequests), "Too many reverse MCP requests", ErrorCode::QueueFull);
        emitLocked({{"jsonrpc", "2.0"}, {"id", pending->id}, {"method", method}, {"params", params}}, parent->channel);
        reverse.emplace(pendingKey, pending);
        while (!pending->done && !closed && !parent->cancellation.isCancelled() && Clock::now() < deadline)
            changed.wait_for(lock, 10ms);
        reverse.erase(pendingKey);
        if (pending->done) {
            if (pending->error) std::rethrow_exception(pending->error);
            return pending->result;
        }
        if (!closed) safeEmitLocked(notification("notifications/cancelled", {{"requestId", pending->id}, {"reason", "Request cancelled or timed out"}}), parent->channel);
        parent->cancellation.throwIfCancelled();
        throw Error(closed ? ErrorCode::ShuttingDown : ErrorCode::Timeout, "MCP reverse request did not complete");
    }
    ii::json::Object list(const std::shared_ptr<Job>& job, const ServerRequestContext& context) {
        const auto field = listField(job->method); Page page;
        const auto cursor = job->params.field("cursor");
        if (!cursor.missing()) {
            rpcRequire(cursor.is_text() && !cursor.text().empty(), "Invalid MCP cursor");
            std::lock_guard lock(mutex);
            const auto found = pages.find(cursor.text());
            rpcRequire(found != pages.end() && found->second.method == job->method && found->second.expires > Clock::now(), "Unknown or expired MCP cursor");
            page = found->second; pageBytes -= page.bytes; pages.erase(found);
        } else {
            page.method = job->method;
            const auto found = options.lists.find(job->method);
            page.items = found == options.lists.end() ? ii::json::Array{} : found->second(context);
            require(page.items.size() <= options.maxListItems, "MCP list exceeds item limit", ErrorCode::ResourceLimit);
            page.bytes = ii::json::serialize(page.items).size();
            require(page.bytes <= options.maxQueuedBytes, "MCP list exceeds byte limit", ErrorCode::ResourceLimit);
            std::set<std::string> names;
            for (const auto& value : page.items) {
                const auto item = value.object();
                const auto nameKey = field == "resources" ? "uri" : field == "resourceTemplates" ? "uriTemplate" : "name";
                require(item[nameKey].is_text() && !item[nameKey].text().empty() && !names.contains(item[nameKey].text()), "Invalid or duplicate MCP list entry");
                if (field == "tools") require(item["inputSchema"].is_object() && (!item.contains("outputSchema") || item["outputSchema"].is_object()), "Invalid MCP tool schema");
                names.insert(item[nameKey].text());
            }
        }
        ii::json::Array items; std::ptrdiff_t bytes = 256;
        while (page.offset < page.items.size() && items.size() < options.listPageSize) {
            const auto size = ii::json::serialize(page.items[page.offset].object()).size() + 1;
            if (bytes + size > options.maxMessageBytes - 256) {
                require(!items.empty(), "MCP list item exceeds frame limit", ErrorCode::ResourceLimit); break;
            }
            bytes += size; items.push_back(page.items[page.offset++]);
        }
        ii::json::Object result{{field, items}};
        if (page.offset < page.items.size()) {
            std::lock_guard lock(mutex); job->cancellation.throwIfCancelled();
            require(!closed && pages.size() < size_t(options.maxListSnapshots) && pageBytes + page.bytes <= options.maxQueuedBytes,
                "MCP list snapshot limit reached", ErrorCode::ResourceLimit);
            const auto next = uuid(); page.expires = Clock::now() + std::chrono::milliseconds(options.cursorTimeoutMs);
            pageBytes += page.bytes; pages.emplace(next, std::move(page)); result["nextCursor"] = next;
        }
        return result;
    }
    void execute(const std::shared_ptr<Job>& job) {
        auto self = shared_from_this(); ii::json::Object response;
        try {
            job->cancellation.throwIfCancelled();
            ServerRequestContext context;
            { std::lock_guard lock(mutex); context = {sessionId, job->id, version, info, clientCaps, job->cancellation, {}, {}}; }
            context.progress = [self, job](const auto& p) { self->progress(job, p); };
            context.requestClient = [self, job](std::string m, ii::json::Object p, int t) { return self->requestClient(job, std::move(m), std::move(p), t); };
            ii::json::Object result;
            if (!listField(job->method).empty()) result = list(job, context);
            else if (job->method == "resources/unsubscribe" && !options.handlers.contains(job->method)) result = {};
            else result = (job->control?options.controlHandlers:options.handlers).at(job->method)(job->params, context);
            job->cancellation.throwIfCancelled(); validateResult(job->method, result);
            if (context.protocolVersion == "2025-03-26") result = legacyResult(job->method, std::move(result));
            response = {{"jsonrpc", "2.0"}, {"id", job->id}, {"result", result}};
        } catch (const RpcError& e) { response = rpcError(job->id, e.rpcCode(), std::string(e.what()), e.data()); }
        catch (const Error& e) { response = rpcError(job->id, e.code() == ErrorCode::InvalidArgument ? -32602 : -32000,
            std::string(e.what()), ii::json::Object{{"error_code", iiLocalLLM::enumName(e.code())}}); }
        catch (const std::exception& e) { response = rpcError(job->id, -32603, std::string(e.what())); }
        catch (...) { response = rpcError(job->id, -32603, "MCP handler failed"); }
        std::lock_guard lock(mutex);
        if (!closed && !job->responded && !job->cancellation.isCancelled()) {
            if (Clock::now() >= job->deadline) response = rpcError(job->id, -32000, "MCP server request timed out");
            if (response.contains("result")) {
                if (job->method == "resources/subscribe") {
                    const auto uri = job->params["uri"].text();
                    if (subscriptions.contains(uri) || subscriptions.size() < options.maxNotifications) subscriptions.insert(uri);
                    else response = rpcError(job->id, -32000, "MCP subscription limit reached");
                }
                if (job->method == "resources/unsubscribe") subscriptions.erase(job->params["uri"].text());
            }
            try { emitLocked(response, job->channel); }
            catch (const Error& e) {
                if (e.code() == ErrorCode::ResourceLimit) safeEmitLocked(rpcError(job->id, -32000, "MCP response exceeds frame limit"), job->channel);
                else stopLocked(std::current_exception());
            }
        }
        if (!closed && !job->responded && job->cancellation.isCancelled() && !job->channel.empty()) {
            // A reverse cancellation or final batch reply is already queued.
            // Close the transport stream only after those messages, and only
            // after the cancelled handler has stopped using its channel.
            try {
                const auto size = encode(ii::json::Object{{"id", job->id}}, options.maxMessageBytes).size() + job->channel.size() * 2;
                require(outgoingBytes + size <= options.maxQueuedBytes, "MCP server output queue is full", ErrorCode::QueueFull);
                outgoing.push_back({ii::json::Item{}, job->channel, job->id}); outgoingBytes += size;
            } catch (...) { stopLocked(std::current_exception()); }
        }
        jobs.erase(job->key); changed.notify_all();
    }
    void receive(const ii::json::Object& message, const std::string& channel) {
        std::unique_lock lock(mutex);
        require(!closed, "MCP server connection is closed", ErrorCode::ShuttingDown);
        ii::json::Item id(nullptr);
        try {
            encode(message, options.maxMessageBytes);
            rpcRequire(message["jsonrpc"] == "2.0", "Invalid JSON-RPC version", -32600);
            if (!message.contains("method")) {
                rpcRequire(message.contains("id") && (message.contains("result") != message.contains("error")), "Invalid JSON-RPC response", -32600);
                const auto found = reverse.find(key(message["id"]));
                if (found == reverse.end()) return; // Late response to an abandoned reverse RPC.
                auto pending = found->second;
                if (pending->done) return;
                if (message.contains("error")) {
                    const auto e = message["error"].object();
                    rpcRequire(e["code"].is_number() && std::trunc(e["code"].number()) == e["code"].number()
                        && e["code"].number() >= INT_MIN && e["code"].number() <= INT_MAX && e["message"].is_text(), "Invalid JSON-RPC error", -32600);
                    pending->error = std::make_exception_ptr(RpcError(e["code"].int32(), e["message"].text(), e.field("data")));
                } else {
                    rpcRequire(message["result"].is_object(), "MCP results must be objects", -32600); pending->result = message["result"].object();
                }
                pending->done = true; changed.notify_all(); return;
            }
            rpcRequire(message["method"].is_text() && !message["method"].text().empty()
                && !message.contains("result") && !message.contains("error"), "Invalid JSON-RPC request", -32600);
            const auto method = message["method"].text(); const auto params = message["params"].object();
            if (!message.contains("id")) {
                if (message.contains("params") && !message["params"].is_object()) return;
                if (method == "notifications/initialized") {
                    if (phase == 1) { phase = 2; changed.notify_all(); }
                    return;
                }
                if (phase != 2) return;
                if (method == "notifications/cancelled") {
                    std::string requestKey; try { requestKey = key(params["requestId"]); } catch (const Error&) { return; }
                    const auto found = jobs.find(requestKey);
                    if (found != jobs.end()) { found->second->cancellation.cancel(); if (const auto frame = batches.cancel(requestKey)) emitFrameLocked(*frame, found->second->channel); }
                    changed.notify_all(); return;
                }
                const auto size = ii::json::serialize(message).size();
                require(notifications.size() < options.maxNotifications && notificationBytes + size <= options.maxQueuedBytes,
                    "MCP server notification queue is full", ErrorCode::ResourceLimit);
                notifications.push_back(message); notificationBytes += size; return;
            }
            std::string requestKey;
            try { requestKey = key(message["id"]); } catch (const Error&) { throw RpcError(-32600, "Invalid MCP request ID"); }
            id = message["id"];
            require(requestKey.size() <= 258 && !seenIds.contains(requestKey), "MCP request ID was reused or exceeds its limit", ErrorCode::ProtocolError);
            require(seenIds.size() < options.maxRequestsPerSession, "MCP session request limit reached", ErrorCode::ResourceLimit);
            seenIds.insert(requestKey);
            rpcRequire(!message.contains("params") || message["params"].is_object(), "MCP params must be an object");
            rpcRequire(!params.contains("_meta") || params["_meta"].is_object(), "MCP _meta must be an object");
            if (method == "initialize") {
                rpcRequire(phase == 0, "MCP connection already initialized", -32600);
                rpcRequire(params["protocolVersion"].is_text() && params["capabilities"].is_object()
                    && params["clientInfo"].is_object() && params["clientInfo"].object()["name"].is_text()
                    && params["clientInfo"].object()["version"].is_text(), "Invalid MCP initialization");
                const auto caps = params["capabilities"].object();
                for (auto it = caps.begin(); it != caps.end(); ++it) rpcRequire(it->second.is_object(), "Invalid client capability");
                info = params["clientInfo"].object(); clientCaps = caps;
                version = std::ranges::contains(options.protocolVersions, params["protocolVersion"].text()) ? params["protocolVersion"].text() : options.protocolVersions.front();
                ii::json::Object result{{"protocolVersion", version}, {"serverInfo", options.implementation}, {"capabilities", capabilities}};
                if (!options.instructions.empty()) result["instructions"] = options.instructions;
                emitLocked({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}, channel); phase = 1; return;
            }
            if (method == "ping") { emitLocked({{"jsonrpc", "2.0"}, {"id", id}, {"result", ii::json::Object{}}}, channel); return; }
            rpcRequire(phase == 2, "MCP connection is not initialized", -32002);
            const auto feature = agent_text::segment(method,'/',0);
            if (std::set<std::string>{"tools", "resources", "prompts"}.contains(feature))
                rpcRequire(capabilities.contains(feature), "MCP capability not available", -32601);
            const bool listMethod = !listField(method).empty();
            const bool unsubscribe = method == "resources/unsubscribe" && capabilities["resources"].object()["subscribe"] == true;
            const bool control=options.controlHandlers.contains(method);
            rpcRequire(listMethod || unsubscribe || control || options.handlers.contains(method), "Unknown MCP method", -32601);
            rpcRequire(!params.contains("task"), "MCP task-augmented requests are not supported");
            if (method == "tools/call" || method == "prompts/get") {
                rpcRequire(params["name"].is_text() && !params["name"].text().empty(), "Missing MCP name");
                rpcRequire(!params.contains("arguments") || params["arguments"].is_object(), "MCP arguments must be an object");
            }
            if (method == "prompts/get") {
                const auto args = params["arguments"].object();
                for (auto it = args.begin(); it != args.end(); ++it) rpcRequire(it->second.is_text(), "MCP prompt arguments must be strings");
            }
            if (method == "resources/read" || method == "resources/subscribe" || method == "resources/unsubscribe")
                rpcRequire(params["uri"].is_text() && !params["uri"].text().empty(), "Missing MCP resource URI");
            if (method == "resources/subscribe")
                rpcRequire(subscriptions.contains(params["uri"].text()) || subscriptions.size() < options.maxNotifications, "MCP subscription limit reached", -32000);
            const auto used=std::count_if(jobs.begin(),jobs.end(),[control](const auto& value){return value.second->control==control;});
            const auto capacity=control?options.maxConcurrentControlRequests+options.maxQueuedControlRequests:options.maxConcurrentRequests+options.maxQueuedRequests;
            rpcRequire(used<capacity, "MCP server request queue is full", -32000);
            auto job = std::make_shared<Job>(); job->id = id; job->key = requestKey; job->method = method; job->params = params;
            job->control=control;
            job->channel = channel;
            job->progressToken = params.field("_meta").object().field("progressToken");
            if (!job->progressToken.missing()) { try { key(job->progressToken); } catch (const Error&) { throw RpcError(-32602, "Invalid MCP progress token"); } }
            job->deadline = Clock::now() + std::chrono::milliseconds(options.requestTimeoutMs);
            jobs.emplace(requestKey, job); auto self = shared_from_this();
            try {work::submit(*(control?controlWorkers:workers),[self,job]{self->execute(job);});} catch(...){jobs.erase(requestKey);throw;}
        } catch (const RpcError& e) { safeEmitLocked(rpcError(id, e.rpcCode(), std::string(e.what()), e.data()), channel); }
        catch (...) { stopLocked(std::current_exception()); throw; }
    }
    void receiveBatch(const ii::json::Array& messages, const std::string& channel) {
        BatchReplies::Prepared prepared;
        {
            std::lock_guard lock(mutex);
            require(!closed, "MCP connection is closed", ErrorCode::ShuttingDown);
            const auto first = messages.empty() ? ii::json::Object{} : messages[0].object();
            const bool legacyInit = phase == 0 && first["method"] == "initialize"
                && first["params"].object()["protocolVersion"] == "2025-03-26" && std::ranges::contains(options.protocolVersions, "2025-03-26");
            if ((!legacyInit && version != "2025-03-26") || messages.empty()) {
                safeEmitLocked(rpcError(nullptr, -32600, "JSON-RPC batches require protocol 2025-03-26"), channel); return;
            }
            try {
                require(messages.size() <= options.maxNotifications, "MCP batch item limit reached", ErrorCode::ResourceLimit);
                encodeValue(messages, options.maxMessageBytes);
                prepared = batches.prepare(messages);
                if (prepared.immediate) emitFrameLocked(*prepared.immediate, channel);
            } catch (...) { stopLocked(std::current_exception()); throw; }
        }
        for (const auto& message : prepared.messages) receive(message, channel);
    }
    void stop() {
        std::lock_guard join(joining);
        { std::lock_guard lock(mutex); stopLocked(); }
        if (timer.joinable()) timer.join();
        work::finish(*workers);
        work::finish(*controlWorkers);
        if (!notifiedClosed) {
            notifiedClosed = true;
            if (options.onClosed) { try { options.onClosed(sessionId); } catch (...) {} }
        }
    }
};
ServerSession::ServerSession(ServerOptions options) : d(std::make_shared<Impl>(std::move(options))) {
    d->timer = std::thread([p = d] { p->tick(); });
}
ServerSession::~ServerSession() { d->stop(); }
std::string ServerSession::id() const { return d->sessionId; }
bool ServerSession::isInitialized() const { std::lock_guard lock(d->mutex); return !d->closed && d->phase == 2; }
bool ServerSession::isClosed() const { std::lock_guard lock(d->mutex); return d->closed; }
bool ServerSession::isControlMethod(const std::string& method) const {return method=="ping"||d->options.controlHandlers.contains(method);}
std::string ServerSession::protocolVersion() const { std::lock_guard lock(d->mutex); return d->version; }
ii::json::Object ServerSession::clientInfo() const { std::lock_guard lock(d->mutex); return d->info; }
ii::json::Object ServerSession::clientCapabilities() const { std::lock_guard lock(d->mutex); return d->clientCaps; }
void ServerSession::receive(const ii::json::Object& message) { receive(message, {}); }
void ServerSession::receive(const ii::json::Object& message, const std::string& channel) {
    require(channel.size() <= 256, "MCP transport channel exceeds limit", ErrorCode::InvalidArgument);
    std::lock_guard lock(d->receiving); d->receive(message, channel);
}
void ServerSession::receiveBatch(const ii::json::Array& messages) { receiveBatch(messages, {}); }
void ServerSession::receiveBatch(const ii::json::Array& messages, const std::string& channel) {
    require(channel.size() <= 256, "MCP transport channel exceeds limit", ErrorCode::InvalidArgument);
    std::lock_guard lock(d->receiving); d->receiveBatch(messages, channel);
}
std::vector<ServerFrame> ServerSession::takeFrames(int waitMs) {
    require(waitMs >= 0, "Invalid MCP message wait", ErrorCode::InvalidArgument);
    std::unique_lock lock(d->mutex);
    if (waitMs) d->changed.wait_for(lock, std::chrono::milliseconds(waitMs), [&] { return d->closed || !d->outgoing.empty(); });
    if (d->failure) std::rethrow_exception(d->failure);
    std::vector<ServerFrame> messages; messages.swap(d->outgoing); d->outgoingBytes = 0; return messages;
}
std::vector<ii::json::Item> ServerSession::takeMessages(int waitMs) {
    std::vector<ii::json::Item> messages;
    for (const auto& frame : takeFrames(waitMs)) if (!frame.message.missing()) messages.push_back(frame.message);
    return messages;
}
std::vector<ii::json::Object> ServerSession::takeNotifications() {
    std::lock_guard lock(d->mutex); std::vector<ii::json::Object> result; result.swap(d->notifications); d->notificationBytes = 0; return result;
}
void ServerSession::notify(std::string method, ii::json::Object params) {
    std::lock_guard lock(d->mutex);
    require(!d->closed && d->phase == 2, "MCP connection is not initialized", ErrorCode::ShuttingDown);
    const auto feature = agent_text::segment(method,'/',1);
    require(std::set<std::string>{"notifications/tools/list_changed", "notifications/resources/list_changed", "notifications/prompts/list_changed", "notifications/resources/updated"}.contains(method)
        && d->capabilities.contains(feature), "MCP notification capability was not negotiated", ErrorCode::InvalidArgument);
    if (method == "notifications/resources/updated") {
        require(params["uri"].is_text(), "Resource update needs a URI", ErrorCode::InvalidArgument);
        if (!d->subscriptions.contains(params["uri"].text())) return;
    }
    try { d->emitLocked(notification(method, params)); } catch (...) { d->stopLocked(std::current_exception()); throw; }
}
void ServerSession::close() { d->stop(); }
void ServerSession::requestClose() { std::lock_guard lock(d->mutex); d->stopLocked(); }
}
