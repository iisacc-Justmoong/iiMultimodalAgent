#include <LanguageLocation.h>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <AgentFiles.h>
#include <RequestId.h>
#include "iiMultimodalAgent/agent/ToolSearch.h"
#include "iiMultimodalAgent/agent/Engine.h"
#include "iiMultimodalAgent/agent/McpConnections.h"
#include "iiMultimodalAgent/mcp/HttpServer.h"
#include "CTestSupport.h"
#include "EventWait.h"
#include <atomic>
#include <algorithm>

using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
namespace m = iiMultimodalAgent::mcp;
namespace {
a::Tool tool(std::string name, std::string description, bool deferred = true) {
    a::Tool value;
    value.definition = {name, description, {{"type", "object"}}, {}, true, true, false, deferred};
    value.execute = [name](const ii::json::Object&, const a::ToolContext&) { return a::ToolResult{name}; };
    return value;
}
bool visible(const a::ModelRequest& request, const std::string& name) {
    return std::any_of(request.tools.begin(), request.tools.end(), [&](const auto& t) { return t.name == name; });
}
class Model final : public a::Model {
public:
    std::vector<a::ModelReply> replies;
    std::vector<a::ModelRequest> requests;
    std::function<void(int)> afterRequest;
    a::ModelReply generate(const a::ModelRequest& r, const CancellationToken&, const TextCallback&) override {
        requests.push_back(r);
        if (afterRequest) afterRequest(requests.size());
        if (replies.empty()) throw Error(ErrorCode::RuntimeFailure, "Unexpected test model request");
        return agent_ctest::consume(replies);
    }
};
void write(const std::string& path, const ii::json::Object& object) {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);
    if (!agent_files::openWrite(file,filePathForIO)) throw std::runtime_error("Fixture write failed");
    agent_files::write(file,ii::json::serialize(object));
}
a::EngineOptions engineOptions(const std::string& state) {
    a::EngineOptions o{.decision={.enabled=false}}; o.sessionsDirectory = state; o.projectContext.enabled = false;
    o.compaction.automatic = false; return o;
}
}
class DiscoveryTests {
public:
    void keywordAndDirectSearch();
    void selectionIsScopedAndPersisted();
    void sameTurnAndChangedSchemaCannotBypassDiscovery();
    void atomicReplacementPreservesSnapshots();
    void configuredHttpToolsAndNotificationRefresh();
    void configErrorsAndCredentialsStayIsolated();
    void configuredStdioReloadAndRecovery();
    void failedConnectionAndDiscoveryDiagnostics();
    void perServerDeadlinesAndReload();
    void validationBeforeEffects();
    void selectionBoundsPolicyAndCompaction();
    void closeDoesNotCancelTheHostsToken();
};
void DiscoveryTests::keywordAndDirectSearch() {
    std::vector<a::ToolDefinition> catalog{
        tool("mcp__society__list_files", "List project files 파일 목록").definition,
        tool("mcp__dreamscapes__generate", "Generate an image 이미지 생성").definition,
        tool("Read", "Read local text", false).definition};
    const auto found = a::searchTools(catalog, "+society files", 1);
    CTEST_COMPARE(found.data["matches"].array(), ii::json::Array{"mcp__society__list_files"});
    CTEST_COMPARE(found.data["tools"].array().front().object()["inputSchema"].object(), catalog.front().inputSchema);
    CTEST_COMPARE(a::searchTools(catalog, "이미지", 5).data["matches"].array(), ii::json::Array{"mcp__dreamscapes__generate"});
    CTEST_COMPARE(a::searchTools(catalog, "mcp__society", 5).data["matches"].array(), ii::json::Array{"mcp__society__list_files"});
    const auto selected = a::searchTools(catalog, "select:Read,mcp__dreamscapes__generate,missing", 5);
    CTEST_COMPARE(selected.data["matches"].array(), (ii::json::Array{"Read", "mcp__dreamscapes__generate"}));
    CTEST_COMPARE(selected.data["missing"].array(), ii::json::Array{"missing"});
    CTEST_THROWS(Error, a::searchTools(catalog, "", 1));
    CTEST_THROWS(Error, a::searchTools(catalog, "files", 0));
}
void DiscoveryTests::selectionIsScopedAndPersisted() {
    agent_ctest::Workspace root; auto registry = std::make_shared<a::ToolRegistry>();
    registry->add(tool("remote", "Remote action"));
    auto model = std::make_shared<Model>();
    model->replies = {{{}, {{"search", "ToolSearch", {{"query", "select:remote"}}}}},
        {{}, {{"call", "remote", {}}}}, {"done", {}}};
    const auto options = engineOptions(root.join("sessions")); std::string id, forkId, emptyFork;
    {
        a::Engine engine(model, registry, std::make_shared<a::RulePolicy>(), options);
        id = engine.createSession("model://test", root.path()).id;
        CTEST_COMPARE(engine.run({id, "Find remote and call it"}).result.get().status, a::RunStatus::Completed);
        CTEST_CHECK(visible(model->requests[0], "ToolSearch")); CTEST_CHECK(!visible(model->requests[0], "remote"));
        CTEST_CHECK(visible(model->requests[1], "remote"));
        CTEST_COMPARE(engine.session(id).messages[4].text, "remote");
        forkId = engine.forkSession(id).id;
        emptyFork = engine.forkSession(id, engine.session(id).messages.front().id).id;
        const auto other = engine.createSession("model://test", root.path());
        model->replies = {{"other", {}}};
        CTEST_COMPARE(engine.run({other.id, "No prior search"}).result.get().status, a::RunStatus::Completed);
        CTEST_CHECK(!visible(model->requests.back(), "remote"));
    }
    a::Engine resumed(model, registry, std::make_shared<a::RulePolicy>(), options);
    for (const auto& session : {id, forkId, emptyFork}) {
        model->replies = {{"resumed", {}}};
        CTEST_COMPARE(resumed.run({session, "Continue"}).result.get().status, a::RunStatus::Completed);
        CTEST_COMPARE(visible(model->requests.back(), "remote"), session != emptyFork);
    }
}
void DiscoveryTests::sameTurnAndChangedSchemaCannotBypassDiscovery() {
    agent_ctest::Workspace root; auto registry = std::make_shared<a::ToolRegistry>(); registry->add(tool("remote", "Remote action"));
    auto model = std::make_shared<Model>();
    model->replies = {{{}, {{"search", "ToolSearch", {{"query", "select:remote"}}}, {"premature", "remote", {}}}}, {"done", {}}};
    a::Engine engine(model, registry, std::make_shared<a::RulePolicy>(), engineOptions(root.join("sessions")));
    const auto id = engine.createSession("model://test", root.path()).id;
    CTEST_COMPARE(engine.run({id, "Search then call in the same batch"}).result.get().status, a::RunStatus::Completed);
    CTEST_CHECK(engine.session(id).messages[3].isError);
    CTEST_CHECK(visible(model->requests.back(), "remote"));
    auto changed = tool("remote", "Changed action");
    registry->replace({"remote"}, {changed});
    model->replies = {{{}, {{"stale", "remote", {}}}}, {"done", {}}};
    CTEST_COMPARE(engine.run({id, "Try old schema"}).result.get().status, a::RunStatus::Completed);
    CTEST_CHECK(!visible(model->requests.back(), "remote"));
    CTEST_CHECK(engine.session(id).messages[7].isError);
}
void DiscoveryTests::atomicReplacementPreservesSnapshots() {
    a::ToolRegistry registry; registry.add(tool("owned", "Original")); registry.add(tool("other", "Host tool"));
    auto snapshot = registry.snapshot();
    CTEST_THROWS(Error, registry.replace({"owned"}, {tool("other", "Collision")}));
    CTEST_COMPARE(registry.get("owned").definition.description, "Original");
    registry.replace({"owned"}, {tool("new", "Replacement")});
    CTEST_THROWS(Error, registry.get("owned"));
    CTEST_COMPARE(snapshot->get("owned").definition.description, "Original");
    CTEST_COMPARE(registry.definitions().size(), 2);
}
void DiscoveryTests::configuredHttpToolsAndNotificationRefresh() {
    agent_ctest::Workspace root; auto exported = std::make_shared<a::ToolRegistry>(); exported->add(tool("one", "First", false));
    m::HttpServerOptions transport; transport.authenticate = [](const std::string& token) { return token == "valid-token" ? "app" : std::string{}; };
    m::HttpServer server([exported](const std::string&) {
        m::ServerOptions o; o.lists["tools/list"] = [exported](const m::ServerRequestContext&) { ii::json::Array out; for (const auto& t : exported->definitions()) out.push_back(a::toJson(t)); return out; };
        o.handlers["tools/call"] = [](const ii::json::Object& params, const m::ServerRequestContext&) {
            return ii::json::Object{{"content", ii::json::Array{ii::json::Object{{"type", "text"}, {"text", params["name"]}}}}};
        }; return o;
    }, transport);
    CTEST_CHECK(server.listen());
    const auto config = root.join(".mcp.json");
    write(config, {{"mcpServers", ii::json::Object{{"app", ii::json::Object{{"type", "http"}, {"url", server.endpoint()},
        {"headers", ii::json::Object{{"Authorization", "Bearer ${TOKEN}"}}}, {"appId", "com.iisacc.example"}}}}}});
    auto registry = std::make_shared<a::ToolRegistry>(); registry->add(tool("local", "Host", false));
    a::McpConnectionOptions o; o.workingDirectory = root.path(); o.configFiles = {config}; o.environment.insert_or_assign("TOKEN", "valid-token"); o.refreshIntervalMs = 25;
    a::McpConnections connections(registry, o);
    CTEST_CHECK_MESSAGE(connections.status().front().object()["state"] == "ready", ii::json::serialize(connections.status()).data());
    const auto remote = registry->get("mcp__app__one"); CTEST_CHECK(remote.definition.deferred);
    CTEST_COMPARE(remote.definition.metadata["app_id"].text(), "com.iisacc.example");
    CTEST_CHECK(!remote.definition.readOnly); // Remote hints never grant local permission.
    auto frozen = registry->snapshot();
    exported->replace({"one"}, {tool("two", "Second", false)});
    const auto ids = server.sessionIds("app"); CTEST_COMPARE(ids.size(), 1);
    server.notify(ids.front(), "notifications/tools/list_changed");
    CTEST_WAIT_VERIFY(registry->definitions().size() == 2 && registry->definitions().back().name == "mcp__app__two", 5000);
    CTEST_COMPARE(frozen->get("mcp__app__one").definition.name, "mcp__app__one");
    connections.close(); CTEST_COMPARE(registry->definitions().size(), 1);
}
void DiscoveryTests::configErrorsAndCredentialsStayIsolated() {
    agent_ctest::Workspace root; const auto path = root.join(".mcp.json");
    write(path, {{"mcpServers", ii::json::Object{{"unavailable", ii::json::Object{{"type", "http"}, {"url", "http://127.0.0.1:1/mcp"},
        {"headers", ii::json::Object{{"Authorization", "Bearer very-secret-token"}}}}}}}});
    a::McpConnectionOptions o; o.workingDirectory = root.path(); o.configFiles = {path}; o.refreshIntervalMs = 0; o.limits.initializeTimeoutMs = 200;
    auto registry = std::make_shared<a::ToolRegistry>(); a::McpConnections connections(registry, o);
    const auto status = ii::json::serialize(connections.status());
    CTEST_CHECK(!status.contains("very-secret-token")); CTEST_CHECK(!status.contains("Authorization"));
    CTEST_COMPARE(connections.status().front().object()["state"].text(), "failed");
    CTEST_COMPARE(connections.status().front().object()["error_phase"], "connect");
    CTEST_CHECK(connections.status().front().object().contains("error_elapsed_ms"));
    write(path, {{"mcpServers", ii::json::Array{}}});
    CTEST_THROWS(Error, connections.reload());
    CTEST_COMPARE(connections.status().size(), 1);
}
void DiscoveryTests::configuredStdioReloadAndRecovery() {
    agent_ctest::Workspace root; iiFileProvider::fsio::ensureDirectory(root.join("work"));
    const auto first = root.join("base.json"), override = root.join("override.json");
    const ii::json::Object entry{{"command", "${PYTHON}"}, {"args", ii::json::Array{"-B", MCP_TEST_PEER}},
        {"cwd", "work"}, {"env", ii::json::Object{{"IILOCAL_MCP_TEST_VALUE", "${MISSING:-literal $(not-executed)}"}}}};
    write(first, {{"mcpServers", ii::json::Object{{"app", entry}, {"disabled", ii::json::Object{{"disabled", true}}}}}});
    write(override, {{"mcpServers", ii::json::Object{}}});
    a::McpConnectionOptions o; o.workingDirectory = root.path(); o.configFiles = {first, override};
    o.environment.insert_or_assign("PYTHON", MCP_TEST_PYTHON); o.environment.erase("MISSING"); o.refreshIntervalMs = 25; o.retryDelayMs = 25;
    o.clientOptions = [root = root.path()](const std::string&) {
        m::ClientOptions client; client.roots = {ii::json::Object{{"uri", agent_location::uri(root)}, {"name", "workspace"}}}; return client;
    };
    auto registry = std::make_shared<a::ToolRegistry>(); a::McpConnections connections(registry, o);
    auto client = connections.client("app"); auto state = client->request("test/state");
    CTEST_COMPARE(state["configuredValue"], "literal $(not-executed)");
    CTEST_COMPARE(iiFileProvider::fsio::text(iiFileProvider::fsio::path(state["cwd"].text())), iiFileProvider::fsio::PathInfo(root.join("work")).canonical());
    CTEST_COMPARE(client->listResources().size(), 1); CTEST_COMPARE(client->listPrompts().size(), 1);
    CTEST_COMPARE(client->request("test/reverse", {{"method", "roots/list"}})["response"].object()["result"].object()["roots"].array().size(), 1);
    const auto old = registry->get("mcp__app__echo");
    const auto oldId = old.definition.metadata["connection_id"];
    connections.reload(); CTEST_COMPARE(connections.client("app"), client);
    CTEST_COMPARE(registry->get("mcp__app__echo").definition.metadata["connection_id"], oldId);
    try { client->request("test/exit"); } catch (const Error&) {}
    CTEST_WAIT_VERIFY(connections.client("app") != client, 5000);
    CTEST_CHECK(client->isClosed());
    CTEST_CHECK(registry->get("mcp__app__echo").definition.metadata["connection_id"] != oldId);
    CTEST_THROWS(Error, old.execute({{"value", "stale"}}, {}));
    auto replacement = entry; replacement["alwaysLoad"] = true;
    write(override, {{"mcpServers", ii::json::Object{{"app", replacement}}}});
    auto recovered = connections.client("app");
    connections.refresh(); CTEST_COMPARE(connections.client("app"), recovered); // No implicit file reload.
    connections.reload(); CTEST_CHECK(recovered->isClosed()); CTEST_CHECK(!registry->get("mcp__app__echo").definition.deferred);
    auto active = connections.client("app");
    write(override, {{"mcpServers", ii::json::Object{{"app", ii::json::Object{{"disabled", true}}}}}});
    connections.reload(); CTEST_CHECK(active->isClosed()); CTEST_CHECK(registry->definitions().empty());
    write(override, {{"mcpServers", ii::json::Object{{"app", ii::json::Object{{"disabled", true}, {"appId", "com.iisacc.renamed"}}}}}});
    connections.reload(); CTEST_COMPARE(connections.status().front().object()["app_id"].text(), "com.iisacc.renamed");
    connections.close(); connections.close();
    CTEST_THROWS(Error, connections.reload());
}
void DiscoveryTests::validationBeforeEffects() {
    agent_ctest::Workspace root; const auto path = root.join("config.json");
    const ii::json::Object valid{{"command", MCP_TEST_PYTHON}, {"args", ii::json::Array{"-B", MCP_TEST_PEER}}};
    int effects = 0;
    a::McpConnectionOptions o; o.workingDirectory = root.path(); o.configFiles = {path}; o.refreshIntervalMs = 0;
    o.clientOptions = [&](const std::string&) { ++effects; return m::ClientOptions{}; };
    const std::vector<ii::json::Object> invalid{
        {{"type", "sse"}, {"url", "http://localhost/mcp"}},
        {{"command", "${UNSET_DISCOVERY_VARIABLE}"}},
        {{"command", "python3"}, {"args", "not-an-array"}},
        {{"type", "http"}, {"url", "https://secret@example.com/mcp"}},
        {{"type", "http"}, {"url", "https://example.com/mcp"}, {"headers", ii::json::Object{{"X-App", "value\r\nInjected: header"}}}},
        {{"type", "http"}, {"url", "https://example.com/mcp"}, {"headers", ii::json::Object{{"X-App\n", "value"}}}},
        {{"command", "python3"}, {"env", ii::json::Object{{"NAME\n", "value"}}}},
        {{"command", "python3"}, {"initializeTimeoutMs", 0}},
        {{"command", "python3"}, {"initializeTimeoutMs", -1}},
        {{"command", "python3"}, {"requestTimeoutMs", 1.5}},
        {{"command", "python3"}, {"requestTimeoutMs", "30000"}},
        {{"command", "python3"}, {"requestTimeoutMs", true}},
        {{"disabled", true}, {"initializeTimeoutMs", nullptr}},
        {{"command", "python3"}, {"initializeTimeoutMs", 2147483648.0}}
    };
    o.environment.erase("UNSET_DISCOVERY_VARIABLE");
    for (const auto& bad : invalid) {
        write(path, {{"mcpServers", ii::json::Object{{"a-valid", valid}, {"z-invalid", bad}}}});
        CTEST_THROWS(Error, a::McpConnections(std::make_shared<a::ToolRegistry>(), o));
        CTEST_COMPARE(effects, 0);
    }
    write(root.join(".mcp.json"), {{"mcpServers", ii::json::Object{{"app", valid}}}});
    o.configFiles.clear();
    a::McpConnections empty(std::make_shared<a::ToolRegistry>(), o);
    CTEST_CHECK(empty.status().empty()); CTEST_COMPARE(effects, 0); // Workspace files require explicit host selection.
}
void DiscoveryTests::failedConnectionAndDiscoveryDiagnostics() {
    agent_ctest::Workspace root; const auto path = root.join("mcp.json"), gate = root.join("release-list");
    auto registry = std::make_shared<a::ToolRegistry>();
    a::McpConnectionOptions o; o.workingDirectory = root.path(); o.configFiles = {path}; o.refreshIntervalMs = 0;
    o.limits.initializeTimeoutMs = 200; o.limits.requestTimeoutMs = 150;
    ii::json::Object peer{{"command", MCP_TEST_PYTHON}, {"args", ii::json::Array{"-B", MCP_TEST_PEER, "hang-initialize"}},
        {"env", ii::json::Object{{"IILOCAL_MCP_TEST_VALUE", "private-configuration"}}}};
    write(path, {{"mcpServers", ii::json::Object{{"peer", peer}}}});
    a::McpConnections failed(registry, o);
    auto status = failed.status().front().object();
    CTEST_COMPARE(status["state"], "failed"); CTEST_COMPARE(status["error_code"], "timeout");
    CTEST_COMPARE(status["error_phase"], "connect"); CTEST_CHECK(status["error_elapsed_ms"].integer() >= 200);
    auto timeout = status["request_timeout"].object();
    CTEST_COMPARE(timeout["method"], "initialize"); CTEST_COMPARE(timeout["timeout_ms"].int32(), 200);
    CTEST_CHECK(timeout["elapsed_ms"].integer() >= 200); CTEST_CHECK(timeout["submitted"].flag());
    CTEST_CHECK(!ii::json::serialize(status).contains("private-configuration"));
    CTEST_CHECK(registry->definitions().empty()); failed.close();

    peer["args"] = ii::json::Array{"-B", MCP_TEST_PEER, "gated-list", gate};
    write(path, {{"mcpServers", ii::json::Object{{"peer", peer}}}});
    o.limits.initializeTimeoutMs = 10000;
    a::McpConnections discovery(registry, o);
    status = discovery.status().front().object();
    CTEST_COMPARE(status["state"], "failed"); CTEST_COMPARE(status["error_phase"], "discover_tools");
    timeout = status["request_timeout"].object();
    CTEST_COMPARE(timeout["method"], "tools/list");
    // Each page receives the remaining aggregate list budget, rounded to ms.
    CTEST_CHECK(timeout["timeout_ms"].int32() > 0 && timeout["timeout_ms"].int32() <= 150);
    CTEST_CHECK(timeout["elapsed_ms"].integer() >= timeout["timeout_ms"].int32());
    CTEST_CHECK(status["error_elapsed_ms"].integer() >= timeout["elapsed_ms"].integer());
    CTEST_CHECK(timeout["submitted"].flag());
    auto client = discovery.client("peer"); CTEST_CHECK(client && client->isConnected());
    CTEST_CHECK(registry->definitions().empty());
    write(gate, {}); discovery.reload();
    status = discovery.status().front().object();
    CTEST_COMPARE(status["state"], "ready"); CTEST_COMPARE(discovery.client("peer"), client);
    CTEST_CHECK(!status.contains("error_code")); CTEST_CHECK(!status.contains("error_phase"));
    CTEST_CHECK(!status.contains("error_elapsed_ms")); CTEST_CHECK(!status.contains("request_timeout"));
    CTEST_COMPARE(registry->definitions().size(), 2);
    peer["command"] = root.join("nonexistent-server"); peer["args"] = ii::json::Array{};
    write(path, {{"mcpServers", ii::json::Object{{"peer", peer}}}}); discovery.reload();
    status = discovery.status().front().object();
    CTEST_COMPARE(status["state"], "failed"); CTEST_COMPARE(status["error_code"], "runtime_unavailable");
    CTEST_COMPARE(status["error_phase"], "connect"); CTEST_CHECK(status["error_elapsed_ms"].integer() >= 0);
    CTEST_CHECK(!status.contains("request_timeout")); CTEST_CHECK(client->isClosed());
}
void DiscoveryTests::perServerDeadlinesAndReload() {
    agent_ctest::Workspace root; const auto path = root.join("mcp.json");
    auto registry = std::make_shared<a::ToolRegistry>();
    a::McpConnectionOptions o; o.workingDirectory = root.path(); o.configFiles = {path}; o.refreshIntervalMs = 0;
    o.limits.initializeTimeoutMs = 100; o.limits.requestTimeoutMs = 2000;
    ii::json::Object peer{{"command", MCP_TEST_PYTHON}, {"args", ii::json::Array{"-B", MCP_TEST_PEER, "delay-initialize", "0.3"}},
        {"initializeTimeoutMs", 3000}, {"requestTimeoutMs", 75}};
    write(path, {{"mcpServers", ii::json::Object{{"slow", peer}}}});
    a::McpConnections connections(registry, o);
    CTEST_COMPARE(connections.status().front().object()["state"], "ready");
    auto client = connections.client("slow"); CTEST_CHECK(client);
    try { client->request("test/slow", {{"delay", .3}}); agent_ctest::fail(__FILE__, __LINE__, "Expected per-server deadline"); }
    catch (const m::RequestTimeoutError& error) { CTEST_COMPARE(error.timeoutMs(), 75); }
    peer["requestTimeoutMs"] = 1000;
    write(path, {{"mcpServers", ii::json::Object{{"slow", peer}}}}); connections.reload();
    CTEST_CHECK(client->isClosed()); client = connections.client("slow"); CTEST_CHECK(client);
    CTEST_COMPARE(client->request("test/slow", {{"delay", .15}, {"value", "reloaded"}})["value"], "reloaded");
    // Removing the override restores the host's short initialization budget.
    peer.erase("initializeTimeoutMs");
    write(path, {{"mcpServers", ii::json::Object{{"slow", peer}}}}); connections.reload();
    auto status = connections.status().front().object();
    CTEST_COMPARE(status["state"], "failed"); CTEST_COMPARE(status["error_phase"], "connect");
    // The same short budget also bounds native child startup. A process-start
    // deadline may fail before there is an initialize RPC to describe.
    if (status["error_code"] == "timeout")
        CTEST_COMPARE(status["request_timeout"].object()["timeout_ms"].int32(), 100);
    else {
        CTEST_COMPARE(status["error_code"], "runtime_unavailable");
        CTEST_CHECK(!status.contains("request_timeout"));
    }
    CTEST_CHECK(client->isClosed());
}
void DiscoveryTests::selectionBoundsPolicyAndCompaction() {
    agent_ctest::Workspace root; auto registry = std::make_shared<a::ToolRegistry>();
    registry->add(tool("first", "First")); registry->add(tool("second", "Second"));
    auto model = std::make_shared<Model>();
    auto options = engineOptions(root.join("sessions")); options.toolSearch.maxResults = 1; options.toolSearch.maxActiveTools = 1;
    a::Engine engine(model, registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Default,
        std::vector<a::PermissionRule>{{"second", a::PermissionBehavior::Deny}}), options);
    const auto id = engine.createSession("model://test", root.path()).id;
    model->replies = {{{}, {{"one", "ToolSearch", {{"query", "first"}}}}},
        {{}, {{"two", "ToolSearch", {{"query", "second"}}}}}, {{}, {{"denied", "second", {}}}}, {"done", {}}};
    CTEST_COMPARE(engine.run({id, "Select two tools"}).result.get().status, a::RunStatus::Completed);
    CTEST_CHECK(!visible(model->requests.back(), "first")); CTEST_CHECK(visible(model->requests.back(), "second"));
    CTEST_CHECK(engine.session(id).messages[6].isError);
    {
        a::SessionStore store(options.sessionsDirectory); auto lease = store.acquire(id);
        a::Compaction checkpoint; checkpoint.id = iiLocalLLM::detail::requestId();
        checkpoint.atMessageId = lease->session().messages.back().id;
        checkpoint.throughMessageId = lease->session().messages[6].id; checkpoint.summary = "Tools were selected; execution of second was denied.";
        checkpoint.retainedUserMessageId = lease->session().messages.front().id;
        checkpoint.inputTokensBefore = 100; checkpoint.inputTokensAfter = 10; lease->compact(checkpoint);
    }
    model->replies = {{"continued", {}}}; CTEST_COMPARE(engine.run({id, "Continue after summary"}).result.get().status, a::RunStatus::Completed);
    CTEST_CHECK(visible(model->requests.back(), "second")); CTEST_CHECK(!visible(model->requests.back(), "first"));
    auto eagerOptions = engineOptions(root.join("eager")); eagerOptions.toolSearch.enabled = false;
    a::Engine eager(model, registry, std::make_shared<a::RulePolicy>(), eagerOptions);
    model->replies = {{"all tools", {}}};
    CTEST_COMPARE(eager.run({eager.createSession("model://test", root.path()).id, "Start"}).result.get().status, a::RunStatus::Completed);
    CTEST_CHECK(visible(model->requests.back(), "first")); CTEST_CHECK(visible(model->requests.back(), "second")); CTEST_CHECK(!visible(model->requests.back(), "ToolSearch"));
}
void DiscoveryTests::closeDoesNotCancelTheHostsToken() {
    agent_ctest::Workspace root; a::McpConnectionOptions options;
    options.workingDirectory = root.path(); options.refreshIntervalMs = 0;
    a::McpConnections connections(std::make_shared<a::ToolRegistry>(), options);
    CancellationToken token; connections.refresh(token); connections.close();
    CTEST_CHECK(!token.isCancelled());
}
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    DiscoveryTests tests;
    runner.run("keywordAndDirectSearch", [&] { tests.keywordAndDirectSearch(); });
    runner.run("selectionIsScopedAndPersisted", [&] { tests.selectionIsScopedAndPersisted(); });
    runner.run("sameTurnAndChangedSchemaCannotBypassDiscovery", [&] { tests.sameTurnAndChangedSchemaCannotBypassDiscovery(); });
    runner.run("atomicReplacementPreservesSnapshots", [&] { tests.atomicReplacementPreservesSnapshots(); });
    runner.run("configuredHttpToolsAndNotificationRefresh", [&] { tests.configuredHttpToolsAndNotificationRefresh(); });
    runner.run("configErrorsAndCredentialsStayIsolated", [&] { tests.configErrorsAndCredentialsStayIsolated(); });
    runner.run("configuredStdioReloadAndRecovery", [&] { tests.configuredStdioReloadAndRecovery(); });
    runner.run("failedConnectionAndDiscoveryDiagnostics", [&] { tests.failedConnectionAndDiscoveryDiagnostics(); });
    runner.run("perServerDeadlinesAndReload", [&] { tests.perServerDeadlinesAndReload(); });
    runner.run("validationBeforeEffects", [&] { tests.validationBeforeEffects(); });
    runner.run("selectionBoundsPolicyAndCompaction", [&] { tests.selectionBoundsPolicyAndCompaction(); });
    runner.run("closeDoesNotCancelTheHostsToken", [&] { tests.closeDoesNotCancelTheHostsToken(); });
    return runner.result();
}
