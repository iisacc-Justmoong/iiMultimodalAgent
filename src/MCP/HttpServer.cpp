#include <iiSDKCore/Core/Text/Number.h>
#include <iiSDKCore/Core/Text/Uri.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <algorithm>
#include <AgentText.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdint>
#include <memory>
#include <RequestId.h>
#include <httplib.h>
#include <iiMultimodalAgent/mcp/HttpServer.h>
#include <iiMultimodalAgent/mcp/Protocol.h>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <limits>
#include <thread>

namespace iiMultimodalAgent::mcp {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using detail::require;
std::string uuid() { return iiLocalLLM::detail::requestId(); }
struct Rejection { int status; std::string message; };
void check(bool value, int status, const std::string& message) { if (!value) throw Rejection{status, message}; }
void reject(httplib::Response& response, int status, const std::string& message) {
    response.status = status;
    if (status == 401) response.set_header("WWW-Authenticate", "Bearer realm=\"iiLocalLLM MCP\"");
    response.set_content(ii::json::serialize(ii::json::Object{{"jsonrpc", "2.0"}, {"error", ii::json::Object{
        {"code", -32000}, {"message", message}}}}), "application/json");
}
template<class F> void guarded(httplib::Response& response, F function) {
    try { function(); }
    catch (const Rejection& error) { reject(response, error.status, error.message); }
    catch (const Error& error) {
        const auto code = error.code();
        reject(response, code == ErrorCode::QueueFull || code == ErrorCode::ResourceLimit ? 429
            : code == ErrorCode::ShuttingDown ? 404 : 400, "MCP request could not be accepted");
    }
    catch (...) { reject(response, 503, "MCP server could not process the request"); }
}
std::string header(const httplib::Request& request, const char* name) {
    check(request.get_header_value_count(name) <= 1, 400, "Duplicate MCP HTTP header");
    return std::string(request.get_header_value(name));
}
bool accepts(const std::string& value, const std::string& type) {
    for (auto item : ii::core::split_fields(ii::core::ascii_lower(value), ',')) {
        const auto fields = ii::core::split_fields(item, ';');
        if (ii::core::trim_ascii(fields.front()) != type) continue;
        bool enabled = true;
        for (std::ptrdiff_t n = 1; n < fields.size(); ++n) {
            const auto field = ii::core::trim_ascii(fields[n]);
            if (field.starts_with("q=")) {
                const auto quality = ii::core::parse_decimal(field.substr(2));
                enabled = quality && *quality > 0 && *quality <= 1;
            }
        }
        if (enabled) return true;
    }
    return false;
}
bool validControl(const ii::json::Item& value) {
    if (!value.is_object()) return false;
    const auto message = value.object();
    if (message["jsonrpc"] != "2.0") return false;
    if (message.contains("method")) return !message.contains("id") && message["method"].is_text()
        && !message["method"].text().empty() && !message.contains("result") && !message.contains("error")
        && (!message.contains("params") || message["params"].is_object());
    try { detail::key(message["id"]); } catch (...) { return false; }
    if (message.contains("result") == message.contains("error")) return false;
    if (message.contains("result")) return message["result"].is_object();
    const auto error = message["error"].object();
    const auto code = error["code"].number(std::numeric_limits<double>::quiet_NaN());
    return error["code"].is_number() && std::isfinite(code) && std::trunc(code) == code
        && code >= INT_MIN && code <= INT_MAX && error["message"].is_text();
}
struct Event { std::uint64_t sequence, order; std::string frame; };
struct Stream {
    const std::string id = uuid();
    std::deque<Event> events;
    std::set<std::string> requestIds;
    std::uint64_t nextSequence = 1, delivered = 0, lease = 0;
    int writers = 0;
    bool background = false, completed = false, control = false;
    Clock::time_point completedAt;
};
struct Session {
    std::string principal;
    std::shared_ptr<ServerSession> protocol;
    std::mutex mutex;
    std::condition_variable changed;
    std::map<std::string, std::shared_ptr<Stream>> streams;
    std::shared_ptr<Stream> background;
    Clock::time_point touched = Clock::now();
    std::ptrdiff_t historyBytes = 0, historyEvents = 0;
    std::uint64_t order = 0, nextLease = 0;
    bool closed = false;
    std::shared_future<void> cleanup;
};
}
class HttpServer::Impl {
public:
    HttpServerFactory factory;
    HttpServerOptions options;
    httplib::Server server;
    std::thread listener, maintenance;
    std::atomic_bool stopping = true;
    std::atomic_int writers = 0, controlWriters = 0;
    mutable std::mutex mutex;
    std::map<std::string, std::shared_ptr<Session>> sessions;
    int initializing = 0;
    std::vector<HttpServerNotification> notifications;
    std::ptrdiff_t notificationBytes = 0;
    std::uint16_t boundPort = 0;
    std::string lastError;

    Impl(HttpServerFactory f, HttpServerOptions o) : factory(std::move(f)), options(std::move(o)) {
        require(factory && options.authenticate && options.maxSessions > 0 && options.maxSessions <= 256
            && options.maxControlStreams >= 1 && options.maxControlStreams <= 64
            && options.maxStreams > 0 && options.maxStreams <= 256 && options.maxStreamsPerSession >= 2
            && options.maxStreamsPerSession <= 4096 && options.maxQueuedConnections > 0
            && options.maxRequestBytes >= 1024 && options.maxHistoryBytes >= 1024 && options.maxHistoryEvents >= 2
            && options.maxNotifications > 0 && options.sessionIdleTimeoutMs > 0 && options.streamRetentionMs > 0
            && options.readTimeoutMs > 0 && options.writeTimeoutMs > 0 && options.heartbeatMs > 0 && options.retryMs >= 0,
            "Invalid MCP HTTP server configuration", ErrorCode::InvalidArgument);
        for (const auto& origin : options.allowedOrigins) {
            const auto url=ii::core::parse_uri(origin);
            require(url && (url->scheme=="http" || url->scheme=="https") &&
                url->path.empty() && !url->query && !url->fragment,
                "MCP allowed origins must be exact HTTP origins", ErrorCode::InvalidArgument);
        }
        // Normal and host-control SSE have separate limits. Four more workers
        // accept cancellation, reverse responses, initialization and DELETE.
        // The control reserve must exist before a burst of blocking requests;
        // dynamic pool growth alone can leave jobs behind the last idle worker.
        server.new_task_queue = [o = options] { return new httplib::ThreadPool(o.maxStreams + o.maxControlStreams + 4, o.maxStreams + o.maxControlStreams + 4, o.maxQueuedConnections); };
        server.set_socket_options([](auto socket) {
            // httplib defaults to SO_REUSEPORT where available. A stateful
            // local endpoint must not distribute sessions among unrelated
            // listeners sharing the same address and port.
#ifdef _WIN32
            httplib::set_socket_opt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
            httplib::set_socket_opt(socket, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
        });
        server.set_payload_max_length(options.maxRequestBytes);
        server.set_read_timeout(std::chrono::milliseconds(options.readTimeoutMs));
        server.set_write_timeout(std::chrono::milliseconds(options.writeTimeoutMs));
        server.set_keep_alive_max_count(1);
        server.set_default_headers({{"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"}});
        server.set_pre_routing_handler([this](const auto& request, auto& response) {
            bool accepted = false;
            guarded(response, [&] { origin(request, response); check(!stopping, 503, "MCP server is stopping"); accepted = true; });
            return accepted ? httplib::Server::HandlerResponse::Unhandled : httplib::Server::HandlerResponse::Handled;
        });
        server.Post("/mcp", [this](const auto& request, auto& response) {
            guarded(response, [&] { post(request, response, authenticate(request)); });
        });
        server.Get("/mcp", [this](const auto& request, auto& response) {
            guarded(response, [&] {
                check(request.method == "GET", 405, "Unsupported MCP HTTP method");
                get(request, response, authenticate(request));
            });
        });
        server.Delete("/mcp", [this](const auto& request, auto& response) {
            guarded(response, [&] { auto session = lookup(request, authenticate(request)); retire(session); response.status = 200; });
        });
        server.Options("/mcp", [this](const auto& request, auto& response) {
            guarded(response, [&] {
                check(request.has_header("Origin"), 400, "MCP preflight requires an origin");
                const auto method = header(request, "Access-Control-Request-Method");
                check(method == "POST" || method == "GET" || method == "DELETE", 405, "Unsupported MCP preflight method");
                const std::string allowed = "authorization, content-type, accept, mcp-session-id, mcp-protocol-version, last-event-id";
                std::set<std::string> fields;
                for (const auto& field : ii::core::split_fields(allowed, ',')) fields.insert(ii::core::trim_ascii(field));
                for (const auto& field : ii::core::split_fields(ii::core::ascii_lower(header(request, "Access-Control-Request-Headers")), ','))
                    check(ii::core::trim_ascii(field).empty() || fields.contains(ii::core::trim_ascii(field)), 400, "Unsupported MCP preflight header");
                response.set_header("Access-Control-Allow-Methods", "POST, GET, DELETE");
                response.set_header("Access-Control-Allow-Headers", allowed); response.status = 204;
            });
        });
        server.set_error_handler([](const auto&, auto& response) {
            if (response.body.empty()) reject(response, response.status, "MCP HTTP request rejected");
        });
    }
    void origin(const httplib::Request& request, httplib::Response& response) {
        const auto suffix = ":" + std::to_string(request.local_port);
        const auto host = header(request, "Host");
        check(host == "127.0.0.1" + suffix || host == "localhost" + suffix, 403, "MCP requires a direct localhost Host");
        if (!request.has_header("Origin")) return;
        const auto value = header(request, "Origin");
        check(value == "http://127.0.0.1" + suffix || value == "http://localhost" + suffix
            || std::ranges::contains(options.allowedOrigins, std::string(value)), 403, "MCP origin is not allowed");
        response.set_header("Access-Control-Allow-Origin", value);
        response.set_header("Access-Control-Expose-Headers", "Mcp-Session-Id, Www-Authenticate");
        response.set_header("Vary", "Origin");
    }
    std::string authenticate(const httplib::Request& request) {
        const auto authorization = header(request, "Authorization");
        check(authorization.size() <= 16384 && ii::core::ascii_lower(authorization.substr(0,7)) == "bearer ", 401, "MCP authentication required");
        std::string principal;
        try { principal = options.authenticate(authorization.substr(7)); }
        catch (...) { throw Rejection{503, "MCP authentication provider failed"}; }
        check(!principal.empty(), 401, "MCP credential is invalid");
        check(principal.size() <= 256 && !principal.contains('\0'), 503, "MCP authentication provider returned an invalid principal");
        return principal;
    }
    std::vector<std::shared_ptr<Session>> snapshot() const {
        std::lock_guard lock(mutex); std::vector<std::shared_ptr<Session>> values;
        for (const auto& [id, session] : sessions) values.push_back(session); return values;
    }
    std::shared_ptr<Session> lookup(const httplib::Request& request, const std::string& principal) {
        const auto id = std::string(header(request, "Mcp-Session-Id"));
        check(!id.empty(), 400, "MCP session ID is required");
        std::shared_ptr<Session> session;
        { std::lock_guard lock(mutex); const auto found = sessions.find(id);
          check(found != sessions.end() && found->second->principal == principal, 404, "MCP session not found"); session = found->second; }
        { std::lock_guard lock(session->mutex); check(!session->closed, 404, "MCP session expired"); session->touched = Clock::now(); }
        const auto revision = header(request, "Mcp-Protocol-Version");
        check(revision.empty() || revision == session->protocol->protocolVersion(), 400, "MCP protocol version does not match the session");
        return session;
    }
    void retire(const std::shared_ptr<Session>& session) {
        std::lock_guard lock(session->mutex);
        if (session->closed) return;
        session->closed = true; session->protocol->requestClose(); session->changed.notify_all();
        try { session->cleanup = std::async(std::launch::async, [protocol = session->protocol] { protocol->close(); }).share(); }
        catch (...) { /* Keep this closed session charged until close() can join it without another thread. */ }
    }
    void eraseStream(Session& session, const std::string& id) {
        const auto found = session.streams.find(id); if (found == session.streams.end()) return;
        for (const auto& event : found->second->events) { session.historyBytes -= event.frame.size(); --session.historyEvents; }
        session.streams.erase(found);
    }
    void expireStreams(Session& session, bool capacity = false, bool control = false) {
        size_t count=0;for(const auto& [id,stream]:session.streams)count+=stream->control==control;
        const auto limit=size_t(control?options.maxControlStreams:options.maxStreamsPerSession);
        for (auto it = session.streams.begin(); it != session.streams.end();) {
            const auto stream = it->second; ++it;
            if (stream->completed && !stream->writers
                && (Clock::now() - stream->completedAt >= std::chrono::milliseconds(options.streamRetentionMs)
                    || (capacity && stream->control==control && count>=limit))) {
                count-=stream->control==control;eraseStream(session,stream->id);
            }
        }
    }
    void append(Session& session, Stream& stream, const std::string& data) {
        const auto sequence = stream.nextSequence++;
        const auto frame = "id: " + stream.id + ":" + std::to_string(sequence)
            + "\nretry: " + std::to_string(options.retryMs) + "\ndata: " + data + "\n\n";
        require(frame.size() <= options.maxHistoryBytes, "MCP HTTP event exceeds replay limit", ErrorCode::ResourceLimit);
        stream.events.push_back({sequence, ++session.order, frame});
        session.historyBytes += frame.size(); ++session.historyEvents;
        while (session.historyBytes > options.maxHistoryBytes || session.historyEvents > options.maxHistoryEvents) {
            std::shared_ptr<Stream> oldest;
            for (const auto& [id, candidate] : session.streams) if (!candidate->events.empty()
                && (!oldest || candidate->events.front().order < oldest->events.front().order)) oldest = candidate;
            require(bool(oldest), "Invalid MCP HTTP replay accounting", ErrorCode::RuntimeFailure);
            session.historyBytes -= oldest->events.front().frame.size(); --session.historyEvents; oldest->events.pop_front();
        }
        session.changed.notify_all();
    }
    std::shared_ptr<Stream> newStream(Session& session, bool background = false, bool control = false) {
        expireStreams(session, true, control);
        size_t count=0;for(const auto& [id,stream]:session.streams)count+=stream->control==control;
        check(count<size_t(control?options.maxControlStreams:options.maxStreamsPerSession),429,"MCP retained stream capacity reached");
        auto stream = std::make_shared<Stream>(); stream->background = background;stream->control=control;
        session.streams.emplace(stream->id, stream); append(session, *stream, {}); return stream;
    }
    struct Writer {
        Impl* owner;
        std::shared_ptr<Session> session;
        std::shared_ptr<Stream> stream;
        std::uint64_t sequence = 0, lease = 0;
        bool charged = false, attached = false;
        Clock::time_point lastWrite = Clock::now();
        std::function<bool()> disconnected;
        ~Writer() {
            if (attached) { std::lock_guard lock(session->mutex); --stream->writers;
                if (stream->lease == lease) stream->lease = 0; session->changed.notify_all(); }
            if (charged) --(stream->control?owner->controlWriters:owner->writers);
        }
        bool send(httplib::DataSink& sink) {
            if (disconnected()) return false;
            std::string frame; std::uint64_t next = sequence; bool done = false;
            {
                std::unique_lock lock(session->mutex);
                auto available = [&] { return session->closed || stream->lease != lease || stream->completed
                    || stream->nextSequence > sequence + 1; };
                if (!available()) session->changed.wait_for(lock, 20ms, available);
                if (session->closed || stream->lease != lease) return false;
                const auto first = stream->events.empty() ? stream->nextSequence : stream->events.front().sequence;
                if (sequence + 1 < first) return false; // Retention overrun; never skip missing events.
                for (const auto& event : stream->events) if (event.sequence > sequence) { frame = event.frame; next = event.sequence; break; }
                done = frame.empty() && stream->completed;
            }
            if (done) { sink.done(); return true; }
            if (frame.empty() && Clock::now() - lastWrite >= std::chrono::milliseconds(owner->options.heartbeatMs)) frame = ": heartbeat\n\n";
            if (frame.empty()) return !disconnected();
            if (!sink.write(frame.data(), size_t(frame.size()))) return false;
            lastWrite = Clock::now(); sequence = next;
            { std::lock_guard lock(session->mutex); stream->delivered = std::max(stream->delivered, sequence); }
            return true;
        }
    };
    // The caller holds the session mutex while it attaches a response writer.
    std::shared_ptr<Writer> attach(const httplib::Request& request, const std::shared_ptr<Session>& session,
        const std::shared_ptr<Stream>& stream, std::uint64_t cursor, bool replace = false) {
        auto writer = std::make_shared<Writer>(); writer->owner = this; writer->session = session; writer->stream = stream;
        auto& charged=stream->control?controlWriters:writers;int count=charged.load();
        do { check(count<(stream->control?options.maxControlStreams:options.maxStreams),429,"MCP active stream capacity reached"); }
        while (!charged.compare_exchange_weak(count, count + 1));
        writer->charged = true;
        check(!session->closed, 404, "MCP session expired");
        check(!stream->lease || replace, 409, "MCP stream already has a reader");
        const auto first = stream->events.empty() ? stream->nextSequence : stream->events.front().sequence;
        check(cursor < stream->nextSequence && cursor + 1 >= first, 410, "MCP replay cursor is no longer available");
        writer->sequence = cursor; writer->lease = ++session->nextLease; writer->disconnected = request.is_connection_closed;
        stream->lease = writer->lease; ++stream->writers; writer->attached = true; session->changed.notify_all(); return writer;
    }
    void streamResponse(httplib::Response& response, const std::shared_ptr<Writer>& writer) {
        response.status = 200;
        response.set_chunked_content_provider("text/event-stream", [writer](size_t, httplib::DataSink& sink) {
            return writer->send(sink);
        });
    }
    void initialize(const httplib::Request& request, httplib::Response& response, const std::string& principal, const ii::json::Item& value) {
        const auto message = value.is_array() ? value.array().front().object() : value.object();
        check(message["method"] == "initialize" && message.contains("id") && (!value.is_array()
            || (value.array().size() == 1 && message["params"].object()["protocolVersion"] == "2025-03-26")), 400, "MCP initialization is required");
        { std::lock_guard lock(mutex); check(!stopping && sessions.size() + size_t(initializing) < size_t(options.maxSessions), 429, "MCP session capacity reached"); ++initializing; }
        struct Reservation { Impl* owner; ~Reservation() { std::lock_guard lock(owner->mutex); --owner->initializing; } } reservation{this};
        auto session = std::make_shared<Session>(); session->principal = principal;
        session->protocol = std::make_shared<ServerSession>(factory(principal));
        if (value.is_array()) session->protocol->receiveBatch(value.array(), "initialize");
        else session->protocol->receive(message, "initialize");
        const auto frames = session->protocol->takeFrames();
        check(frames.size() == 1, 400, "MCP initialization did not complete");
        const auto result = frames[0].message;
        const auto object = result.is_array() ? result.array().front().object() : result.object();
        if (!object.contains("result")) {
            response.status = 400; response.set_content(detail::encodeValue(result, options.maxRequestBytes), "application/json"); return;
        }
        const auto revision = header(request, "Mcp-Protocol-Version");
        check(revision.empty() || revision == session->protocol->protocolVersion(), 400, "Unsupported MCP protocol version");
        session->background = newStream(*session, true);
        const auto encoded = detail::encodeValue(result, options.maxRequestBytes);
        { std::lock_guard lock(mutex); check(!stopping, 503, "MCP server is stopping"); sessions.emplace(session->protocol->id(), session); }
        response.set_header("Mcp-Session-Id", session->protocol->id()); response.status = 200;
        response.set_content(encoded, "application/json");
    }
    void post(const httplib::Request& request, httplib::Response& response, const std::string& principal) {
        const auto accept = header(request, "Accept");
        check(accepts(accept, "application/json") && accepts(accept, "text/event-stream"), 406, "MCP POST requires JSON and SSE Accept types");
        check(ii::core::ascii_lower(ii::core::trim_ascii(ii::core::split_fields(header(request, "Content-Type"), ';').front())) == "application/json", 415, "MCP POST requires application/json");
        check(!request.has_header("Last-Event-ID"), 400, "MCP stream resumption requires GET");
        const auto bytes = std::string(request.body); const std::string decoded = bytes;const bool decoderInvalid=!ii::core::valid_utf8(decoded); check(!decoderInvalid, 400, "MCP JSON must be UTF-8");
        const auto document = ii::json::read_document(bytes).value_or(ii::json::Item{});
        check((document.is_object() || (document.is_array() && !document.array().empty())), 400, "Invalid MCP JSON envelope");
        const ii::json::Item value = document.is_array() ? ii::json::Item(document.array()) : ii::json::Item(document.object());
        if (!request.has_header("Mcp-Session-Id")) { initialize(request, response, principal, value); return; }
        auto session = lookup(request, principal);
        check(!value.is_array() || session->protocol->protocolVersion() == "2025-03-26", 400, "MCP batches require protocol 2025-03-26");
        const auto messages = value.is_array() ? value.array() : ii::json::Array{value};
        bool responds = false, control = true; std::set<std::string> ids;
        for (const auto& item : messages) {
            const auto message = item.object(); responds |= !validControl(item);
            // A mixed legacy batch never promotes ordinary requests into the
            // reserved class. Notifications/reverse replies need no SSE slot.
            if(!validControl(item))control&=session->protocol->isControlMethod(message["method"].text());
            check(message["method"] != "initialize", 400, "MCP session is already initialized");
            if (message.contains("method") && message.contains("id")) {
                try { ids.insert(detail::key(message["id"])); } catch (...) { check(value.is_array(), 400, "Invalid MCP request ID"); }
            }
        }
        if (!value.is_array() && responds) {
            const auto message = value.object();
            check(message["jsonrpc"] == "2.0" && message["method"].is_text() && !message["method"].text().empty()
                && message.contains("id") && !message.contains("result") && !message.contains("error"), 400, "Invalid MCP request envelope");
        }
        std::shared_ptr<Stream> stream; std::shared_ptr<Writer> writer;
        if (responds) {
            std::lock_guard lock(session->mutex);
            check((control?controlWriters:writers)<(control?options.maxControlStreams:options.maxStreams),429,"MCP active stream capacity reached");
            stream = newStream(*session,false,control); stream->requestIds = ids;
            try { writer = attach(request, session, stream, 0); }
            catch (...) { eraseStream(*session, stream->id); throw; }
        }
        const auto channel = stream ? stream->id : std::string{};
        if (value.is_array()) session->protocol->receiveBatch(value.array(), channel);
        else session->protocol->receive(value.object(), channel);
        // The protocol queues cancellation completion after the handler and
        // any reverse cancellation/batch reply. A socket close never cancels.
        if (writer) streamResponse(response, writer); else response.status = 202;
    }
    void get(const httplib::Request& request, httplib::Response& response, const std::string& principal) {
        check(accepts(header(request, "Accept"), "text/event-stream"), 406, "MCP GET requires SSE Accept");
        auto session = lookup(request, principal); const auto cursor = header(request, "Last-Event-ID");
        std::shared_ptr<Writer> writer;
        { std::lock_guard lock(session->mutex);
          if (cursor.empty()) writer = attach(request, session, session->background, session->background->delivered);
          else {
              check(cursor.size() <= 128, 400, "Invalid MCP replay cursor");
              const auto colon = cursor.rfind(':'); bool ok = false;
              const auto sequence = agent_text::decimal<std::uint64_t>(cursor.substr(colon + 1),&ok);
              check(colon > 0 && ok && sequence > 0 && std::to_string(sequence) == cursor.substr(colon + 1), 400, "Invalid MCP replay cursor");
              const auto found = session->streams.find(std::string(cursor.substr(0,colon)));
              check(found != session->streams.end(), 410, "MCP replay stream is no longer available");
              writer = attach(request, session, found->second, sequence, true);
          }
        }
        streamResponse(response, writer);
    }
    void pump() {
        while (!stopping) {
            for (const auto& session : snapshot()) {
                try {
                    if (session->protocol->isClosed()) { retire(session); }
                    else {
                        const auto frames = session->protocol->takeFrames();
                        const auto received = session->protocol->takeNotifications();
                        bool expired = false;
                        {
                            std::lock_guard lock(session->mutex);
                            if (!session->closed) {
                                for (const auto& frame : frames) {
                                    const auto found = frame.channel.empty() ? session->background : session->streams.contains(frame.channel) ? session->streams.at(frame.channel) : nullptr;
                                    if (!found || found->completed) continue;
                                    if (frame.message.missing()) {
                                        if (found->requestIds.erase(detail::key(frame.cancelledRequestId)) && found->requestIds.empty()) {
                                            found->completed = true; found->completedAt = Clock::now();
                                        }
                                        continue;
                                    }
                                    const auto message = frame.message;
                                    append(*session, *found, ii::core::trim_ascii(detail::encodeValue(message, options.maxHistoryBytes)));
                                    if (!found->background && (message.is_array() || (message.is_object() && !message.object().contains("method")))) {
                                        found->completed = true; found->completedAt = Clock::now();
                                    }
                                }
                                expireStreams(*session);
                                bool active = false;
                                for (const auto& [id, stream] : session->streams) active |= stream->writers || (!stream->background && !stream->completed);
                                expired = !active && Clock::now() - session->touched >= std::chrono::milliseconds(options.sessionIdleTimeoutMs);
                                session->changed.notify_all();
                            }
                        }
                        if (expired) retire(session);
                        if (!received.empty()) {
                            std::lock_guard lock(mutex);
                            for (const auto& message : received) {
                                const auto bytes = ii::json::serialize(message).size();
                                require(notifications.size() < options.maxNotifications && notificationBytes + bytes <= options.maxHistoryBytes,
                                    "MCP HTTP host notification queue is full", ErrorCode::ResourceLimit);
                                notifications.push_back({session->protocol->id(), session->principal, message}); notificationBytes += bytes;
                            }
                        }
                    }
                    bool cleaned = false;
                    { std::lock_guard lock(session->mutex); cleaned = session->closed && session->cleanup.valid()
                        && session->cleanup.wait_for(0ms) == std::future_status::ready; }
                    if (cleaned) { std::lock_guard lock(mutex); sessions.erase(session->protocol->id()); }
                } catch (...) { retire(session); }
            }
            std::this_thread::sleep_for(10ms);
        }
    }
    bool listen(std::uint16_t requested) {
        if (!stopping || listener.joinable()) { lastError = "MCP HTTP server is already listening"; return false; }
        const int port = requested ? (server.bind_to_port("127.0.0.1", requested) ? int(requested) : -1) : server.bind_to_any_port("127.0.0.1");
        if (port < 1) { server.stop(); lastError = "Cannot bind MCP HTTP server"; return false; }
        boundPort = std::uint16_t(port); stopping = false; lastError.clear();
        try {
            maintenance = std::thread([this] { pump(); });
            listener = std::thread([this] {
                try { server.listen_after_bind(); }
                catch (...) { server.stop(); server.decommission(); }
                stopping = true;
            });
        }
        catch (...) { close(); throw; }
        server.wait_until_ready();
        if (!server.is_running()) { close(); lastError = "Cannot start MCP HTTP listener"; return false; }
        return true;
    }
    void close() {
        stopping = true; server.stop();
        const auto remaining = snapshot(); for (const auto& session : remaining) retire(session);
        if (maintenance.joinable()) maintenance.join();
        if (listener.joinable()) listener.join();
        // A bind/accept race can mark httplib decommissioned after the first
        // stop. Reset it only after the accept thread has finished.
        server.stop();
        const auto finalSessions = snapshot();
        for (const auto& session : finalSessions) { retire(session); session->protocol->close(); }
        { std::lock_guard lock(mutex); sessions.clear(); notifications.clear(); notificationBytes = 0; }
        boundPort = 0;
    }
};
HttpServer::HttpServer(HttpServerFactory factory, HttpServerOptions options) : d(std::make_unique<Impl>(std::move(factory), std::move(options))) {}
HttpServer::~HttpServer() { close(); }
bool HttpServer::listen(std::uint16_t port) { return d->listen(port); }
std::uint16_t HttpServer::port() const { return d->boundPort; }
std::string HttpServer::endpoint() const { return std::string("http://127.0.0.1:" + std::to_string(port()) + "/mcp"); }
std::string HttpServer::errorString() const { return d->lastError; }
void HttpServer::close() { d->close(); }
std::vector<std::string> HttpServer::sessionIds(const std::string& principal) const {
    std::vector<std::string> result;
    for (const auto& session : d->snapshot()) if ((principal.empty() || principal == session->principal) && session->protocol->isInitialized()) result.push_back(session->protocol->id());
    return result;
}
void HttpServer::notify(const std::string& sessionId, std::string method, ii::json::Object params) {
    std::shared_ptr<Session> session;
    { std::lock_guard lock(d->mutex); const auto found = d->sessions.find(sessionId);
      require(found != d->sessions.end(), "MCP HTTP session not found", ErrorCode::NotFound); session = found->second; }
    session->protocol->notify(std::move(method), std::move(params));
}
std::vector<HttpServerNotification> HttpServer::takeNotifications() {
    std::lock_guard lock(d->mutex); auto result = std::move(d->notifications); d->notifications.clear(); d->notificationBytes = 0; return result;
}
}
