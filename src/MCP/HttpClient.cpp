#include <iiNetwork/Http.h>
#include <iiSDKCore/Core/Text/Uri.h>
#include <iiSDKCore/Runtime/Callbacks.h>
#include <thread>
#include <string_view>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <set>
#include <cstdint>
#include <memory>
#include <AgentText.h>
#include <iiMultimodalAgent/mcp/HttpClient.h>
#include <iiMultimodalAgent/mcp/ClientTransport.h>
#include <iiMultimodalAgent/mcp/Protocol.h>
#include <chrono>
#include <cstring>
#include <limits>
#include <vector>

namespace iiMultimodalAgent::mcp {
HttpError::HttpError(int status, std::string challenge)
    : Error(status == 401 || status == 403 ? ErrorCode::Unauthorized : ErrorCode::ProtocolError,
        "MCP HTTP status " + std::to_string(status) + "; request was not replayed"),
      status_(status), challenge_(std::move(challenge)) {}
namespace {
using namespace detail;
using Clock = std::chrono::steady_clock;
// Each POST owns a finite forward-only byte stream. A reconnect may
// resume SSE with GET, but cannot rewind previously consumed request bytes.
struct Exchange {
    std::unique_ptr<ii::network::Http> transport;
    std::string upload, received;
    std::size_t sent=0;
    ii::network::HeaderFields fields;
    std::optional<ii::network::HttpResponse> reply;
    int status=0;
    bool overflow=false;
    std::string requestKey;
    std::string method;
    bool initialize = false, initializedNotification = false, control = false, background = false;
    bool completed = false, stopped = false, headersRead = false, sse = false;
    bool streamBeginning = true, afterCr = false, eventHadId = false;
    std::string json, line, data, eventType, eventId, lastEventId;
    std::uint64_t retryMs = 1000;
    int retries = 0;
    Clock::time_point started, resumeAt;
    bool awaitingResume = false;
    std::ptrdiff_t bufferedBytes() const { return json.size() + line.size() + data.size() + eventType.size() + eventId.size() + lastEventId.size(); }
};
bool headerValue(const std::string& value) {
    for (unsigned char ch : value) if (ch < 0x20 || ch == 0x7f) return false;
    return true;
}
class HttpTransport final : public ClientTransport {
    HttpOptions options;
    ii::runtime::EventLoop loop{8192};
    std::vector<std::shared_ptr<Exchange>> exchanges;
    std::vector<std::string> deferred;
    std::ptrdiff_t deferredBytes = 0;
    std::string session, version;
    bool ready = false, listeningStarted = false;
    int maxExchanges() const {
        return int(std::min<std::int64_t>(1000000, std::int64_t(options.maxPendingRequests)
            + options.maxServerRequests + options.maxNotificationCount + 4));
    }
    void release(Exchange& e) {
        // No callback holds a strong reference to its owner. Retire the
        // exchange before any resumed stream can see the old body.
        e.transport.reset();e.reply.reset();e.received.clear();e.upload.clear();e.sent=0;
    }
    ii::network::HttpRequest networkRequest(const std::string& accept, const std::string& cursor = {}) {
        ii::network::HttpRequest request;
        request.url=options.endpoint;
        request.proxy.type=ii::network::ProxyType::disabled;
        request.headers.emplace("Accept",accept);
        request.user_agent="iiLocalLLM-MCP/0.13.2";
        request.maximum_bytes=std::numeric_limits<std::size_t>::max();
        request.timeout=std::chrono::hours(24);
        request.initial_response_timeout=std::chrono::milliseconds(options.initializeTimeoutMs);
        request.version=ii::network::HttpVersion::http1_1;
        for (auto it = options.headers.cbegin(); it != options.headers.cend(); ++it)
            request.headers.emplace(it->first, it->second);
        if (options.bearerToken) {
            std::string credential;
            try { credential = options.bearerToken(); }
            catch (...) { throw Error(ErrorCode::ConsumerFailure, "MCP credential provider failed"); }
            require(credential.size() <= 16384 && headerValue(credential), "Invalid MCP bearer credential", ErrorCode::InvalidArgument);
            if (!credential.empty()) request.headers.emplace("Authorization", "Bearer " + credential);
        }
        if (!session.empty()) request.headers.emplace("Mcp-Session-Id", session);
        if (!version.empty()) request.headers.emplace("Mcp-Protocol-Version", version);
        if (!cursor.empty()) request.headers.emplace("Last-Event-ID", cursor);
        return request;
    }
    void issue(const std::shared_ptr<Exchange>& e, const std::string& body = {}) {
        const bool get = e->background || e->awaitingResume;
        auto request = networkRequest(get ? "text/event-stream" : "application/json, text/event-stream", get ? e->lastEventId : std::string{});
        const auto weak=std::weak_ptr<Exchange>(e);
        e->fields.clear();e->status=0;e->overflow=false;
        if(!get) {
            request.method="POST";
            // After negotiation the caller owns the per-request deadline.
            if(!e->initialize)request.initial_response_timeout=request.timeout;
            request.headers.emplace("Content-Type","application/json");
            e->upload=body;e->sent=0;
            request.upload_size=body.size();
            request.upload=[weak](char* buffer,std::size_t capacity) -> std::size_t {
                const auto item=weak.lock();
                if(!item || item->sent==item->upload.size())return 0;
                const auto length=std::min(capacity,item->upload.size()-item->sent);
                std::memcpy(buffer,item->upload.data()+item->sent,length);
                item->sent+=length;
                if(item->sent==item->upload.size()){item->upload.clear();item->sent=0;}
                return length;
            };
        }
        request.received_headers=[weak](long code,const auto& fields) {
            const auto item=weak.lock();
            if(!item)return false;
            if(code>=200){item->fields=fields;item->status=static_cast<int>(code);}
            return true;
        };
        request.consume=[weak,limit=std::size_t(options.maxQueuedBytes)](std::string_view chunk) {
            const auto item=weak.lock();
            if(!item)return false;
            if(chunk.size()>limit-item->received.size()){item->overflow=true;return false;}
            item->received+=chunk;
            return true;
        };
        e->transport=std::make_unique<ii::network::Http>(loop);
        auto admitted=e->transport->request(std::move(request),[weak](ii::network::HttpResponse reply) {
            if(auto item=weak.lock())item->reply=std::move(reply);
        });
        require(bool(admitted),"Cannot start MCP HTTP exchange",ErrorCode::RuntimeFailure);
        e->started = Clock::now(); e->headersRead = false; e->sse = false;
        e->json.clear(); e->line.clear(); e->data.clear(); e->eventId.clear(); e->eventType.clear();
        e->eventHadId = false; e->streamBeginning = true; e->afterCr = false; e->awaitingResume = false;
    }
    void startListening() {
        if (!ready || listeningStarted || !options.listenForNotifications) return;
        listeningStarted = true;
        auto e = std::make_shared<Exchange>(); e->background = true; e->retryMs = options.reconnectDelayMs;
        exchanges.push_back(e); issue(e);
    }
    void deliver(Exchange& e, const std::string& bytes, std::vector<TransportEvent>& events) {
        const auto document = ii::json::read_document(bytes).value_or(ii::json::Item{});
        require((document.is_object() || document.is_array()), "MCP HTTP response is not JSON-RPC");
        const auto messages = document.is_array() ? document.array() : ii::json::Array{document.object()};
        for (const auto& value : messages) {
            const auto message = value.object();
            if (message.contains("id") && !message.contains("method")) {
                require(!e.requestKey.empty() && key(message["id"]) == e.requestKey && !e.completed,
                    "MCP HTTP response arrived on the wrong request stream");
                e.completed = true;
                if (e.initialize) version = message["result"].object()["protocolVersion"].text();
            }
        }
        events.push_back({bytes, {}, {}, false}); e.retries = 0;
    }
    void line(Exchange& e, std::vector<TransportEvent>& events) {
        auto value = std::move(e.line); e.line.clear();
        if (e.streamBeginning) {
            if (value.starts_with("\xef\xbb\xbf")) value.erase(0, 3);
            e.streamBeginning = false;
        }
        if (value.empty()) {
            const bool duplicate = e.eventHadId && !e.eventId.empty() && e.eventId == e.lastEventId;
            if (e.eventHadId) e.lastEventId = e.eventId;
            if (!e.data.empty()) {
                e.data.erase(e.data.size()-(1));
                if (!e.data.empty() && !duplicate && (e.eventType.empty() || e.eventType == "message"))
                    deliver(e, e.data, events);
            }
            e.data.clear(); e.eventType.clear(); e.eventId.clear(); e.eventHadId = false;
            return;
        }
        if (value.starts_with(':')) return;
        const auto colon = value.find(':');
        const auto field = colon == std::string::npos ? value : value.substr(0,colon);
        auto body = colon == std::string::npos ? std::string{} : value.substr(colon + 1);
        if (body.starts_with(' ')) body.erase(0, 1);
        if (field == "data") e.data += body + '\n';
        else if (field == "event") e.eventType = body;
        else if (field == "id" && !body.contains('\0')) {
            const std::string decoded = body;const bool decoderInvalid=!ii::core::valid_utf8(decoded);
            require(!decoderInvalid && body.size() <= 4096 && headerValue(body), "Invalid MCP SSE event ID");
            e.eventId = body; e.eventHadId = true;
        } else if (field == "retry" && !body.empty()) {
            const bool digits = std::all_of(body.begin(), body.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
            bool ok = false; const auto delay = agent_text::decimal<std::uint64_t>(body,&ok);
            if (digits) e.retryMs = ok ? delay : std::numeric_limits<std::uint64_t>::max();
        }
    }
    void sse(Exchange& e, const std::string& bytes, std::vector<TransportEvent>& events) {
        for (char byte : bytes) {
            if (e.afterCr) { e.afterCr = false; if (byte == '\n') continue; }
            if (byte == '\r' || byte == '\n') { line(e, events); e.afterCr = byte == '\r'; }
            else e.line += byte;
            require(e.bufferedBytes() <= options.maxMessageBytes, "MCP SSE event exceeds limit", ErrorCode::ResourceLimit);
        }
    }
    void fail(Exchange& e, std::vector<TransportEvent>& events, std::exception_ptr error, bool expired = false) {
        events.push_back({{}, e.requestKey, error, expired}); e.stopped = true;
    }
    void read(const std::shared_ptr<Exchange>& holder, std::vector<TransportEvent>& events) {
        auto& e = *holder;
        if (!e.transport) return;
        require(!e.overflow,"MCP HTTP input exceeds aggregate buffer limit",ErrorCode::ResourceLimit);
        const int status=e.status;
        if (status && !e.headersRead) {
            e.headersRead = true;
            if (status == 404 && !session.empty() && !e.initialize) {
                ready = false;
                fail(e, events, std::make_exception_ptr(HttpError(status)), true); return;
            }
            if (status == 405 && e.background && e.lastEventId.empty()) { e.stopped = true; return; }
            if ((e.control && status != 202) || (!e.control && status != 200)) {
                const auto challenge = e.fields.get("WWW-Authenticate").value_or("");
                require(challenge.size() <= 16384, "MCP authentication challenge exceeds limit", ErrorCode::ResourceLimit);
                fail(e, events, std::make_exception_ptr(HttpError(status, challenge))); return;
            }
            if (e.initialize && e.fields.contains("Mcp-Session-Id")) {
                const auto sid = e.fields.get("Mcp-Session-Id").value_or("");
                require(sid.size() <= 4096 && std::all_of(sid.begin(), sid.end(), [](unsigned char c) { return c >= 0x21 && c <= 0x7e; }), "Invalid MCP HTTP session ID");
                session = sid;
            }
            if (!e.control) {
                const auto type = ii::core::ascii_lower(ii::core::trim_ascii(ii::core::split_fields(e.fields.get("Content-Type").value_or(""), ';').front()));
                e.sse = type == "text/event-stream";
                require(e.sse || (!e.background && type == "application/json"), "Unsupported MCP HTTP response content type");
            }
        }
        if(!e.received.empty()) {
            auto bytes=std::exchange(e.received,{});
            if (e.sse) sse(e,bytes,events); else e.json+=bytes;
            require(e.bufferedBytes()<=options.maxMessageBytes,"MCP HTTP response exceeds limit",ErrorCode::ResourceLimit);
        }
        if (e.completed) { e.stopped = true; return; }
        if (!e.reply) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - e.started).count();
            if ((e.background && !e.headersRead && elapsed >= options.initializeTimeoutMs) || (e.control && elapsed >= options.requestTimeoutMs))
                fail(e, events, std::make_exception_ptr(Error(ErrorCode::Timeout, "MCP HTTP exchange timed out")));
            return;
        }
        if (e.control && status == 202 && e.reply->error.empty()) {
            require(e.json.empty(), "MCP HTTP 202 response must have no body");
            if (e.initializedNotification) ready = true;
            e.stopped = true; return;
        }
        if (!e.sse && status == 200 && e.reply->error.empty()) {
            deliver(e, e.json, events);
            require(e.completed, "MCP HTTP JSON response does not complete the request");
            e.stopped = true; return;
        }
        if (e.sse && (e.background || !e.lastEventId.empty()) && e.retries < options.maxReconnectAttempts) {
            ++e.retries; release(e); e.awaitingResume = true;
            e.resumeAt = e.retryMs > std::uint64_t(std::numeric_limits<int>::max()) ? Clock::time_point::max()
                : Clock::now() + std::chrono::milliseconds(e.retryMs);
            return;
        }
        fail(e, events, std::make_exception_ptr(Error(ErrorCode::RuntimeFailure,
            "MCP HTTP connection ended before its response (network error " + std::to_string(e.reply->native_error)
            + ", method " + e.method.substr(0,128) + "); remote outcome may be unknown")));
    }
public:
    explicit HttpTransport(HttpOptions o) : options(std::move(o)) {
        const auto url=ii::core::parse_uri(options.endpoint);
        const bool loopback=url && (ii::core::ascii_lower(url->host)=="localhost" ||
            (ii::network::IpAddress::parse(url->host) && ii::network::IpAddress::parse(url->host)->is_loopback()));
        require(url && !url->fragment && (url->scheme=="https" || (url->scheme=="http" && (loopback || options.allowInsecureHttp)))
            && options.reconnectDelayMs >= 0 && options.maxReconnectAttempts >= 0 && options.maxReconnectAttempts <= 100,
            "MCP endpoint requires HTTPS or explicit trusted HTTP; invalid URL or retry limits", ErrorCode::InvalidArgument);
        const std::set<std::string> reserved{"accept", "authorization", "host", "content-type", "content-length", "transfer-encoding",
            "connection", "cookie", "proxy-authorization", "mcp-session-id", "mcp-protocol-version", "last-event-id"};
        static const agent_text::Pattern field(agent_text::anchor("[!#$%&'*+.^_`|~0-9A-Za-z-]+"));
        std::ptrdiff_t headerBytes = 0;
        for (auto it = options.headers.cbegin(); it != options.headers.cend(); ++it) {
            headerBytes += it->first.size() + it->second.size();
            require(field.search(std::string(it->first)).matched() && !reserved.contains(ii::core::ascii_lower(it->first))
                && headerValue(it->second) && headerBytes <= 16384, "Invalid or reserved MCP HTTP header", ErrorCode::InvalidArgument);
        }
    }
    void start() override {}
    void send(const std::string& bytes) override {
        std::ptrdiff_t retained = deferredBytes;
        for (const auto& e : exchanges) retained += e->upload.size();
        require(retained + bytes.size() <= options.maxQueuedBytes, "MCP HTTP upload queue is full", ErrorCode::QueueFull);
        const auto document = ii::json::read_document(bytes).value_or(ii::json::Item{}); const auto message = document.object();
        const auto method = message["method"].text();
        if (method == "notifications/cancelled") {
            const auto cancelled = key(message["params"].object()["requestId"]);
            for (auto& e : exchanges) if (e->requestKey == cancelled) { e->stopped = true; release(*e); }
            for (auto it = deferred.begin(); it != deferred.end();) {
                const auto item = ii::json::read_document(*it).value_or(ii::json::Item{}).object();
                if (item.contains("id") && key(item["id"]) == cancelled) { deferredBytes -= it->size(); it = deferred.erase(it); }
                else ++it;
            }
        }
        if (!ready && !method.empty() && method != "initialize" && method != "notifications/initialized") {
            require(deferredBytes + bytes.size() <= options.maxQueuedBytes, "MCP HTTP initialization queue is full", ErrorCode::QueueFull);
            deferred.push_back(bytes); deferredBytes += bytes.size(); return;
        }
        auto e = std::make_shared<Exchange>();
        e->method = method.empty() ? "response" : method;
        e->initialize = method == "initialize"; e->initializedNotification = method == "notifications/initialized";
        e->control = !message.contains("method") || !message.contains("id");
        if (!e->control) e->requestKey = key(message["id"]);
        e->retryMs = options.reconnectDelayMs;
        require(exchanges.size() < size_t(maxExchanges()), "MCP HTTP exchange capacity reached", ErrorCode::QueueFull);
        exchanges.push_back(e); issue(e, bytes);
        // Before an SSE initialize result arrives, a resumption GET can still
        // identify the requested revision. The negotiated result replaces it.
        if (e->initialize) version = message["params"].object()["protocolVersion"].text();
    }
    std::vector<TransportEvent> poll() override {
        if(!loop.poll())std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::vector<TransportEvent> events;
        for (const auto& e : exchanges) {
            if (e->stopped) continue;
            if (e->awaitingResume && Clock::now() >= e->resumeAt) issue(e);
            read(e, events);
            std::ptrdiff_t total = 0;
            for (const auto& other : exchanges) total += other->bufferedBytes();
            for (const auto& event : events) total += event.message.size();
            require(total <= options.maxQueuedBytes, "MCP HTTP input exceeds aggregate buffer limit", ErrorCode::ResourceLimit);
        }
        for (auto it = exchanges.begin(); it != exchanges.end();) {
            if ((*it)->stopped) { release(**it); it = exchanges.erase(it); }
            else ++it;
        }
        if (ready) {
            startListening();
            const auto waiting = std::move(deferred); deferred.clear(); deferredBytes = 0;
            for (const auto& bytes : waiting) send(bytes);
        }
        return events;
    }
    void reset() override {
        for (auto& e : exchanges) release(*e);
        exchanges.clear(); deferred.clear(); deferredBytes = 0;
        session.clear(); version.clear(); ready = false; listeningStarted = false;
    }
    void close() override {
        const auto sid = session;
        for (auto& e : exchanges) release(*e);
        exchanges.clear();
        if (!sid.empty() && options.shutdownTimeoutMs > 0) {
            try {
                auto request=networkRequest("application/json, text/event-stream");
                request.method="DELETE";request.timeout=std::chrono::milliseconds(options.shutdownTimeoutMs);
                request.initial_response_timeout=request.timeout;request.maximum_bytes=options.maxMessageBytes;
                (void)ii::network::perform_http(std::move(request));
            } catch (...) { /* Destruction never overrides a request/credential failure. */ }
        }
        reset();
    }
};
}
HttpClient::HttpClient(HttpOptions options, ClientOptions client)
    : Client(std::make_unique<HttpTransport>(options), options, std::move(client)) {}
}
