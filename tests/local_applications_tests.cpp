#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <AgentFiles.h>
#include "native_link.h"
#include "iiMultimodalAgent/mcp/LocalApplications.h"
#include "iiMultimodalAgent/mcp/HttpClient.h"
#include "iiMultimodalAgent/agent/McpConnections.h"
#include "iiMultimodalAgent/agent/McpServer.h"
#include "iiMultimodalAgent/agent/ObjectTools.h"
#include "CTestSupport.h"
#include "EventWait.h"
#include <future>
#include <thread>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
namespace m = iiMultimodalAgent::mcp;
using namespace std::chrono_literals;
namespace {
ii::json::Object schema() { return {{"type", "object"}, {"additionalProperties", false}}; }
a::ToolDefinition definition() { return {"status", "Read actual application state", schema(), {}, true, true}; }
m::ServerOptions echoServer() {
    m::ServerOptions server;
    server.lists["tools/list"] = [](const auto&) { return ii::json::Array{a::toJson(definition())}; };
    server.handlers["tools/call"] = [](const auto&, const auto&) {
        return ii::json::Object{{"content", ii::json::Array{ii::json::Object{{"type", "text"}, {"text", "app response"}}}}};
    };
    return server;
}
void write(const std::string& path, const ii::json::Object& value) {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);
    if (!agent_files::openWrite(file,filePathForIO)) throw std::runtime_error("Fixture write failed");
    file.setPermissions(std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    agent_files::write(file,ii::json::serialize(value));
}
ii::json::Object read(const std::string& path) {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path); if (!agent_files::openRead(file,filePathForIO)) throw std::runtime_error("Fixture read failed");
    return ii::json::read_document(agent_files::read(file,file.size())).value_or(ii::json::Item{}).object();
}
m::HttpOptions clientOptions(const m::LocalApplicationEndpoint& endpoint) {
    m::HttpOptions options; options.endpoint = endpoint.endpoint;
    options.bearerToken = [token = endpoint.bearerToken] { return token; };
    options.initializeTimeoutMs = 2000; options.requestTimeoutMs = 2000; return options;
}
}
class LocalApplicationTests {
public:
    void initTestCase() {
#if !(defined(__unix__) || defined(__APPLE__)) || TARGET_OS_IPHONE || defined(__ANDROID__)
        agent_ctest::skip("Private local application registration requires desktop POSIX");
#endif
    }
    void authenticatedRegistrationAndRemoval();
    void privateDirectoryAndRecords();
    void rejectRemoteCommandsMalformedAndStaleRecords();
    void automaticRefreshAndCredentialRedaction();
    void appRefreshDoesNotRereadCommandConfiguration();
    void objectThreadAndOwnerLifetime();
    void timedOutAndCancelledQueuedActionsAreDiscarded();
    void timeoutAfterDispatchReportsPossibleEffects();
    void shutdownDoesNotWaitForTheUiThread();
};
void LocalApplicationTests::authenticatedRegistrationAndRemoval() {
    agent_ctest::Workspace root; const auto directory = root.join("apps");
    CTEST_CHECK(m::discoverLocalApplications(directory).applications.empty());
    m::LocalApplicationServer server({"com.iisacc.test", "Actual fixture app", "1"}, echoServer(), {directory});
    CTEST_CHECK_MESSAGE(server.listen(), (server.errorString()).c_str());
    const auto found = m::discoverLocalApplications(directory);
    CTEST_COMPARE(found.error, ErrorCode::None); CTEST_COMPARE(found.applications.size(), 1);
    const auto endpoint = found.applications.front();
    CTEST_COMPARE(endpoint.application.id, std::string("com.iisacc.test"));
    CTEST_COMPARE(endpoint.serverName, server.serverName()); CTEST_COMPARE(endpoint.endpoint, server.endpoint());
    CTEST_CHECK(endpoint.bearerToken.size() >= 32);
    m::HttpClient client(clientOptions(endpoint));
    CTEST_COMPARE(client.serverInfo()["name"].text(), std::string("Actual fixture app"));
    CTEST_COMPARE(client.request("tools/call", {{"name", "status"}, {"arguments", ii::json::Object{}}})["content"].array().size(), 1);
    auto wrong = clientOptions(endpoint); wrong.bearerToken = [] { return std::string(43, 'x'); };
    CTEST_THROWS(Error, m::HttpClient(wrong));
    const auto oldInstance = endpoint.instanceId; const auto oldPath = server.registrationPath();
    server.close(); CTEST_CHECK(!agent_ctest::exists(oldPath));
    CTEST_CHECK(m::discoverLocalApplications(directory).applications.empty());
    CTEST_CHECK(server.listen()); CTEST_CHECK(m::discoverLocalApplications(directory).applications.front().instanceId != oldInstance);
}
void LocalApplicationTests::privateDirectoryAndRecords() {
#if defined(__unix__) || defined(__APPLE__)
    agent_ctest::Workspace root; const auto directory = root.join("apps");
    m::LocalApplicationServer server({"com.iisacc.test", "Fixture", "1"}, echoServer(), {directory});
    CTEST_CHECK(server.listen());
    struct stat info{}; CTEST_CHECK(!stat(std::string(directory).data(), &info)); CTEST_COMPARE(info.st_mode & 0777, mode_t(0700));
    CTEST_CHECK(!stat(std::string(server.registrationPath()).data(), &info)); CTEST_COMPARE(info.st_mode & 0777, mode_t(0600));
    const auto alias = root.join("alias"); CTEST_CHECK(createNativeTestLink(directory, alias));
    CTEST_CHECK(m::discoverLocalApplications(alias).applications.empty());
    CTEST_CHECK(iiFileProvider::fsio::setMode(server.registrationPath(), std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::others_read));
    CTEST_COMPARE(m::discoverLocalApplications(directory).rejectedRecords, 1);
    CTEST_CHECK(iiFileProvider::fsio::setMode(server.registrationPath(), std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
    const auto recordAlias = root.join("hardlink.json");
    CTEST_CHECK(!link(std::string(server.registrationPath()).data(), std::string(recordAlias).data()));
    CTEST_COMPARE(m::discoverLocalApplications(directory).rejectedRecords, 1);
    CTEST_CHECK(agent_ctest::remove(recordAlias));
    CTEST_CHECK(!chmod(std::string(directory).data(), 0777));
    CTEST_COMPARE(m::discoverLocalApplications(directory).error, ErrorCode::Unauthorized);
    m::LocalApplicationServer refused({"com.iisacc.test", "Fixture", "1"}, echoServer(), {directory});
    CTEST_CHECK(!refused.listen());
    CTEST_CHECK(!chmod(std::string(directory).data(), 0700));
#endif
}
void LocalApplicationTests::rejectRemoteCommandsMalformedAndStaleRecords() {
    agent_ctest::Workspace root; const auto directory = root.join("apps");
    m::LocalApplicationServer server({"com.iisacc.test", "Fixture", "1"}, echoServer(), {directory}); CTEST_CHECK(server.listen());
    const auto good = read(server.registrationPath());
    auto bad = good; bad["endpoint"] = "https://example.com/mcp"; write(server.registrationPath(), bad);
    CTEST_COMPARE(m::discoverLocalApplications(directory).rejectedRecords, 1);
    bad = good; bad["endpoint"] = "http://127.0.0.1:123/mcp?token=private"; write(server.registrationPath(), bad);
    CTEST_COMPARE(m::discoverLocalApplications(directory).rejectedRecords, 1);
    bad = good; bad["command"] = "/never/execute/this"; write(server.registrationPath(), bad);
    CTEST_COMPARE(m::discoverLocalApplications(directory).rejectedRecords, 1);
    bad = good; bad["pid"] = 1.5; write(server.registrationPath(), bad);
    CTEST_COMPARE(m::discoverLocalApplications(directory).rejectedRecords, 1);
#if defined(__unix__) || defined(__APPLE__)
    const auto child = fork(); CTEST_CHECK(child >= 0);
    if (!child) _exit(0);
    int status = 0; CTEST_COMPARE(waitpid(child, &status, 0), child);
    bad = good; bad["pid"] = std::int64_t(child); write(server.registrationPath(), bad);
    CTEST_COMPARE(m::discoverLocalApplications(directory).staleRecords, 1);
    CTEST_CHECK(agent_ctest::remove(server.registrationPath()));
    CTEST_CHECK(!mkfifo(std::string(server.registrationPath()).data(), 0600));
    CTEST_COMPARE(m::discoverLocalApplications(directory).rejectedRecords, 1);
    CTEST_CHECK(::unlink(server.registrationPath().c_str())==0);
#endif
    write(server.registrationPath(), good);
    m::LocalApplicationServer other({"com.iisacc.test", "Second instance", "1"}, echoServer(), {directory}); CTEST_CHECK(other.listen());
    CTEST_COMPARE(m::discoverLocalApplications(directory).applications.size(), 2);
    const auto limited = m::discoverLocalApplications(directory, 1);
    CTEST_COMPARE(limited.applications.size(), 1); CTEST_CHECK(limited.truncated);
}
void LocalApplicationTests::automaticRefreshAndCredentialRedaction() {
    agent_ctest::Workspace root; const auto directory = root.join("apps");
    auto registry = std::make_shared<a::ToolRegistry>();
    a::McpConnectionOptions options; options.workingDirectory = root.path(); options.localApplicationsDirectory = directory;
    options.refreshIntervalMs = 20; options.retryDelayMs = 20;
    a::McpConnections connections(registry, options);
    m::LocalApplicationServer server({"com.iisacc.test", "Fixture", "1"}, echoServer(), {directory}); CTEST_CHECK(server.listen());
    CTEST_WAIT_COMPARE_TIMEOUT(registry->definitions().size(), 1, 5000);
    const auto first = registry->definitions().front(); CTEST_CHECK(first.deferred);
    CTEST_COMPARE(first.metadata["app_id"].text(), std::string("com.iisacc.test"));
    CTEST_COMPARE(first.metadata["discovery_source"].text(), std::string("local_application"));
    const auto endpoint = m::discoverLocalApplications(directory).applications.front();
    CTEST_CHECK(!ii::json::serialize(connections.status()).contains(endpoint.bearerToken));
    CTEST_CHECK(!ii::json::serialize(a::toJson(first)).contains(endpoint.bearerToken));
    const auto old = registry->get(first.name);
    CTEST_COMPARE(old.execute({}, {}).text, std::string("app response"));
    auto oldClient = connections.client(server.serverName()); CTEST_CHECK(oldClient);
    server.close();
    CTEST_WAIT_VERIFY(registry->definitions().empty(), 5000);
    // Automatic refresh publishes the registry before closing old transports
    // outside its locks. Observe both completion conditions independently.
    CTEST_WAIT_VERIFY(oldClient->isClosed(), 5000);
    CTEST_THROWS(Error, old.execute({}, {}));
    CTEST_CHECK(server.listen()); CTEST_WAIT_COMPARE_TIMEOUT(registry->definitions().size(), 1, 5000);
    CTEST_CHECK(registry->definitions().front().metadata["connection_id"] != first.metadata["connection_id"]);
}
void LocalApplicationTests::appRefreshDoesNotRereadCommandConfiguration() {
    agent_ctest::Workspace root; const auto directory = root.join("apps");
    m::LocalApplicationServer server({"com.iisacc.test", "Fixture", "1"}, echoServer(), {directory}); CTEST_CHECK(server.listen());
    const auto endpoint = m::discoverLocalApplications(directory).applications.front();
    const auto config = root.join("mcp.json");
    write(config, {{"mcpServers", ii::json::Object{{"fixed", ii::json::Object{{"type", "http"}, {"url", endpoint.endpoint},
        {"headers", ii::json::Object{{"Authorization", "Bearer " + std::string(endpoint.bearerToken)}}}}}}}});
    a::McpConnectionOptions options; options.workingDirectory = root.path(); options.configFiles = {config};
    options.localApplicationsDirectory = directory; options.refreshIntervalMs = 0;
    auto registry = std::make_shared<a::ToolRegistry>(); a::McpConnections connections(registry, options);
    CTEST_COMPARE(connections.status().size(), 2); CTEST_CHECK(agent_ctest::remove(config));
    connections.refresh(); CTEST_COMPARE(connections.status().size(), 2);
    CTEST_CHECK(connections.client("fixed")->isConnected());
    CTEST_THROWS(Error, connections.reload());
    CTEST_CHECK(connections.client("fixed")->isConnected());
}
void LocalApplicationTests::objectThreadAndOwnerLifetime() {
    ii::runtime::EventLoop events(64);
    auto owner=std::make_unique<ii::runtime::CallbackScope>(events);
    const auto thread=std::this_thread::get_id();
    auto tool=a::objectTool(*owner,definition(),[thread,answer=42](const auto&,const auto&){
        if(std::this_thread::get_id()!=thread)throw std::runtime_error("Wrong thread");
        return a::ToolResult{"owner state",{{"answer",answer}}};
    });
    auto result = std::async(std::launch::async, [&] { return tool.execute({}, {}); });
    INBOX_WAIT_VERIFY(result.wait_for(0ms) == std::future_status::ready, 3000);
    CTEST_COMPARE(result.get().data["answer"].int32(), 42);
    owner.reset();
    auto destroyed = std::async(std::launch::async, [&] { return tool.execute({}, {}); });
    INBOX_WAIT_VERIFY(destroyed.wait_for(0ms) == std::future_status::ready, 3000);
    CTEST_THROWS(Error, (void)destroyed.get());
}
void LocalApplicationTests::timedOutAndCancelledQueuedActionsAreDiscarded() {
    ii::runtime::EventLoop events(64);ii::runtime::CallbackScope owner(events); int effects = 0;
    auto tool = a::objectTool(owner, definition(), [&](const auto&,const auto&) { ++effects; return a::ToolResult{"changed"}; }, 30);
    auto timeout = std::async(std::launch::async, [&] { return tool.execute({}, {}); });
    CTEST_CHECK(timeout.wait_for(2000ms) == std::future_status::ready); // Keep the owner loop idle until dispatch expires.
    const auto result = timeout.get(); CTEST_CHECK(result.isError); CTEST_COMPARE(result.data["dispatch_started"].flag(), false);
     (void)events.poll();CTEST_COMPARE(effects, 0);
    a::ToolContext context;
    tool = a::objectTool(owner, definition(), [&](const auto&,const auto&) { ++effects; return a::ToolResult{"changed"}; }, 1000);
    auto cancelled = std::async(std::launch::async, [&] { return tool.execute({}, context); });
    std::this_thread::sleep_for(30ms); context.cancellation.cancel();
    CTEST_CHECK(cancelled.wait_for(2000ms) == std::future_status::ready);
    CTEST_THROWS(Error, (void)cancelled.get());
     (void)events.poll();CTEST_COMPARE(effects, 0);
}
void LocalApplicationTests::timeoutAfterDispatchReportsPossibleEffects() {
    ii::runtime::EventLoop events(64);ii::runtime::CallbackScope owner(events); int effects = 0;
    auto tool = a::objectTool(owner, definition(), [&](const auto&,const auto&) {
        std::this_thread::sleep_for(200ms); ++effects; return a::ToolResult{"changed"};
    }, 40);
    auto call = std::async(std::launch::async, [&] { return tool.execute({}, {}); });
    INBOX_WAIT_VERIFY(call.wait_for(0ms) == std::future_status::ready, 3000);
    const auto result = call.get(); CTEST_CHECK(result.isError); CTEST_CHECK(result.data["dispatch_started"].flag()); CTEST_COMPARE(effects, 1);
}
void LocalApplicationTests::shutdownDoesNotWaitForTheUiThread() {
    agent_ctest::Workspace root; ii::runtime::EventLoop events(64);ii::runtime::CallbackScope owner(events); int effects = 0;
    auto registry = std::make_shared<a::ToolRegistry>();
    registry->add(a::objectTool(owner, definition(), [&](const auto&,const auto&) { ++effects; return a::ToolResult{"changed"}; }, 10000));
    a::McpServerOptions bridge; bridge.workingDirectory = root.path();
    m::LocalApplicationServer server({"com.iisacc.test", "Fixture", "1"},
        a::mcpServerOptions(registry, std::make_shared<a::RulePolicy>(), bridge), {root.join("apps")});
    CTEST_CHECK(server.listen());
    m::HttpClient client(clientOptions(m::discoverLocalApplications(root.join("apps")).applications.front()));
    auto call = std::async(std::launch::async, [&] { return client.request("tools/call", {{"name", "status"}, {"arguments", ii::json::Object{}}}); });
    std::this_thread::sleep_for(100ms);
    auto elapsed=std::chrono::steady_clock::now(); elapsed=std::chrono::steady_clock::now(); server.close(); CTEST_CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-elapsed).count() < 2000);
    CTEST_CHECK(call.wait_for(2000ms) == std::future_status::ready);
    try { (void)call.get(); } catch (const Error&) {}
     (void)events.poll();CTEST_COMPARE(effects, 0);
}
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    LocalApplicationTests tests;
    try { tests.initTestCase(); }
    catch (const agent_ctest::SkippedCase& skipped) { std::cerr << "initTestCase: skipped: " << skipped.reason << '\n'; return 77; }
    catch (const std::exception& error) { std::cerr << "initTestCase: " << error.what() << '\n'; return 1; }
    catch (...) { std::cerr << "initTestCase: unexpected exception\n"; return 1; }
    runner.run("authenticatedRegistrationAndRemoval", [&] { tests.authenticatedRegistrationAndRemoval(); });
    runner.run("privateDirectoryAndRecords", [&] { tests.privateDirectoryAndRecords(); });
    runner.run("rejectRemoteCommandsMalformedAndStaleRecords", [&] { tests.rejectRemoteCommandsMalformedAndStaleRecords(); });
    runner.run("automaticRefreshAndCredentialRedaction", [&] { tests.automaticRefreshAndCredentialRedaction(); });
    runner.run("appRefreshDoesNotRereadCommandConfiguration", [&] { tests.appRefreshDoesNotRereadCommandConfiguration(); });
    runner.run("objectThreadAndOwnerLifetime", [&] { tests.objectThreadAndOwnerLifetime(); });
    runner.run("timedOutAndCancelledQueuedActionsAreDiscarded", [&] { tests.timedOutAndCancelledQueuedActionsAreDiscarded(); });
    runner.run("timeoutAfterDispatchReportsPossibleEffects", [&] { tests.timeoutAfterDispatchReportsPossibleEffects(); });
    runner.run("shutdownDoesNotWaitForTheUiThread", [&] { tests.shutdownDoesNotWaitForTheUiThread(); });
    return runner.result();
}
