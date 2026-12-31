#include "../ConsumerWorkspace.h"
#include <PathInfo.h>
#include <iiSDKCore/Runtime/Callbacks.h>
#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <memory>
#include <iiMultimodalAgent/agent/RuntimeMount.h>
#include <iiMultimodalAgent>
#include <atomic>
#include <iostream>
#include <condition_variable>
#include <future>
#include <mutex>

namespace a = iiMultimodalAgent::agent;
namespace h = ii::harness;
#define CHECK(...)                                                                                           \
    do {                                                                                                     \
        if (!(__VA_ARGS__))                                                                                  \
            throw std::runtime_error(#__VA_ARGS__);                                                          \
    } while (false)

namespace {
// Exercise the actual agent engine, its transcript and ToolRunner with a deterministic model.
// No service, input device or user desktop is contacted.
struct Planner final : a::Model {
    std::function<a::ModelReply(const a::ModelRequest&)> next;
    a::ModelReply generate(const a::ModelRequest& request, const iiMultimodalAgent::CancellationToken& stop,
                           const iiMultimodalAgent::TextCallback&) override {
        stop.throwIfCancelled();
        return next(request);
    }
};
bool offered(const a::ModelRequest& request, const std::string& name) {
    return std::any_of(request.tools.begin(), request.tools.end(),
                       [&](const auto& t) { return t.name == name; });
}
a::ModelReply call(std::string tool, std::string argument = {}) {
    return {{}, {{{}, tool, {{"argument", argument}}}}};
}
struct Host {
    agent_ctest::Workspace root;
    std::string workspace = root.join("workspace");
    ii::runtime::Runtime core{{.workers = 1, .capacity = 8}};
    ii::runtime::EventLoop loop;
    std::shared_ptr<Planner> model = std::make_shared<Planner>();
    std::shared_ptr<a::ToolRegistry> registry = std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::PermissionPolicy> policy = std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    a::EngineOptions options;
    Host() {
        CHECK(root.isValid() && iiFileProvider::fsio::ensureDirectory(workspace));
        options.sessionsDirectory = root.join("sessions");
        options.skills.enabled = false;
        options.projectContext.enabled = false;
        options.compaction.automatic = false;
        options.decision.enabled = false;
    }
};

// Existing tools and the new native tools use one model, one hook stream and one durable session.
void mixedRun() {
    Host host;
    int approvals = 0, hooks = 0, calls = 0;
    a::Tool local;
    local.definition = {"document.info", "Read document", {{"type", "object"}}, {}, true};
    local.execute = [](const auto&, const auto&) { return a::ToolResult{"Draft"}; };
    host.registry->add(local);
    host.options.permission = [&](const auto& action, const auto&, const auto&) {
        ++approvals;
        return action.name == "runtime.resize" && action.arguments["argument"] == "2";
    };
    host.options.hooks = {[&](const a::HookInput& input, const auto&) {
        if (input.kind == a::HookKind::BeforeTool)
            ++hooks;
        return a::HookResult{};
    }};
    h::Config limits;
    limits.inspect = h::Grant::allow;
    limits.resize = h::Grant::ask;
    limits.max_workers = 2;
    auto mount = std::make_shared<a::RuntimeMount>(host.core, host.loop, std::move(limits));
    host.model->next = [&](const a::ModelRequest& req) -> a::ModelReply {
        CHECK(offered(req, "runtime.inspect") && offered(req, "document.info") &&
              !offered(req, "process.act"));
        const auto& last = req.messages.back();
        switch (++calls) {
        case 1:
            CHECK(last.text.contains("read") && last.text.contains("pointer"));
            return call("runtime.inspect");
        case 2:
            CHECK(!last.isError && last.text.contains("\"workers\":1"));
            return {{}, {{{}, "document.info", {}}}};
        case 3:
            CHECK(last.text == "Draft");
            return call("runtime.resize", "2");
        default:
            CHECK(last.text == "workers=2");
            return {"done"};
        }
    };
    a::Engine engine(host.model, host.registry, host.policy, host.options);
    auto s = engine.createSession("test", host.workspace);
    const std::vector<h::Input> input{{h::Kind::text, "text/plain", "read"},
                                      {h::Kind::pointer, "application/json", "{\"pointer\":2}"}};
    auto r = engine.runMounted(a::withInputs({s.id}, input), mount).result.get();
    if (r.status != a::RunStatus::Completed)
        std::cerr << r.errorMessage << '\n';
    CHECK(r.status == a::RunStatus::Completed && r.text == "done" && r.turns == 4);
    CHECK(host.core.stats().workers == 2 && approvals == 1 && hooks == 3);
    CHECK(engine.session(s.id).messages.size() == 8);
    CHECK(a::pendingToolCalls(engine.session(s.id).messages).empty());
    CHECK(mount->execute(h::Observe{}).snapshot->stats.workers == 2);
    host.model->next = [](const auto& req) -> a::ModelReply {
        CHECK(!offered(req, "runtime.inspect") && !offered(req, "runtime.resize") &&
              offered(req, "document.info"));
        return {"unmounted"};
    };
    CHECK(engine.run({s.id, "continue"}).result.get().text == "unmounted");
    CHECK(host.registry->definitions().size() == 1);
}

// One grant cannot bypass host veto or make an action visible through a filtered registry.
void permissions() {
    for (int mode = 0; mode < 4; ++mode) {
        Host host;
        bool approved = false;
        h::Config options;
        options.resize = h::Grant::ask;
        options.max_workers = 3;
        options.authorize = [&](const h::Review&) { return mode != 1 || !approved; };
        host.options.permissionResponse = [&](const auto&, const auto&, const auto&) {
            approved = true;
            a::PermissionResponse r{mode == 0 ? a::PermissionBehavior::Deny : a::PermissionBehavior::Allow};
            if (mode == 2)
                r.updatedArguments = ii::json::Object{{"argument", "3"}};
            return r;
        };
        if (mode == 3)
            host.options.toolFilter = [](const auto& t) { return t.name != "runtime.resize"; };
        host.model->next = [mode](const auto& req) -> a::ModelReply {
            if (mode == 3) {
                CHECK(!offered(req, "runtime.resize"));
                return {"filtered"};
            }
            if (req.messages.back().role == a::MessageRole::Tool) {
                CHECK(req.messages.back().isError);
                return {"rejected"};
            }
            return call("runtime.resize", "2");
        };
        a::Engine engine(host.model, host.registry, host.policy, host.options);
        auto s = engine.createSession("test", host.workspace);
        auto mount = std::make_shared<a::RuntimeMount>(host.core, host.loop, std::move(options));
        auto r = engine.runMounted({s.id, "resize"}, mount).result.get();
        CHECK(r.status == a::RunStatus::Completed && approved == (mode != 3) &&
              host.core.stats().workers == 1);
    }
}
// Only a real control-capable callback may propose a resize. The proposal goes back through
// the visible registry and the same host permissions, without replaying the callback.
void controlProposal() {
    for (int mode = 0; mode < 3; ++mode) {
        Host host;
        int calls = 0, approvals = 0, origin = 0;
        h::Config options;
        options.inspect = h::Grant::allow;
        options.resize = h::Grant::ask;
        options.max_workers = 2;
        options.authorize = [&](const h::Review& r) {
            if (r.call.tool == "runtime.resize" && r.origin == "vendor.adjust")
                ++origin;
            return true;
        };
        auto mount = std::make_shared<a::RuntimeMount>(host.core, host.loop, std::move(options));
        CHECK(mount
                  ->execute(h::Slot{{"vendor.adjust", "Suggest worker count"},
                                    h::Grant::allow,
                                    h::Access::control,
                                    [&](const h::Invocation& job) {
                                        ++calls;
                                        CHECK(job.snapshot && job.snapshot->stats.workers == 1);
                                        return h::Reply{"proposed", 2};
                                    }})
                  .status == h::Status::ready);
        host.options.permission = [&](const auto& c, const auto& d, const auto&) {
            ++approvals;
            return mode == 0 && c.name == "runtime.resize" && d.reason.contains("vendor.adjust");
        };
        if (mode == 2)
            host.options.toolFilter = [](const auto& d) { return d.name != "runtime.resize"; };
        host.model->next = [&](const auto& req) -> a::ModelReply {
            if (req.messages.back().role != a::MessageRole::Tool)
                return call("vendor.adjust");
            CHECK(req.messages.back().isError == (mode != 0));
            if (mode == 0)
                CHECK(req.messages.back().text == "proposed\nworkers=2");
            return {"done"};
        };
        a::Engine engine(host.model, host.registry, host.policy, host.options);
        auto session = engine.createSession("test", host.workspace);
        auto r = engine.runMounted({session.id, "adjust"}, mount).result.get();
        CHECK(r.status == a::RunStatus::Completed && r.text == "done" && calls == 1);
        CHECK(approvals == (mode == 2 ? 0 : 1) && origin == (mode == 2 ? 0 : (mode == 0 ? 2 : 1)));
        CHECK(host.core.stats().workers == (mode == 0 ? 2 : 1));
    }
}

// The shared object must be driven by the durable engine too. A malformed reply is a failed
// tool result, the next call proposes a separately approved resize, and removal unloads the slot.
void mountedPlugin(const char* path) {
    Host host;
    h::Config options;
    options.inspect = h::Grant::allow;
    options.resize = h::Grant::ask;
    options.max_workers = 2;
    auto mount = std::make_shared<a::RuntimeMount>(host.core, host.loop, std::move(options));
    auto library = ii::plugin::Plugin::load(path);
    CHECK(library);
    auto slot = h::core_slot(std::move(*library), "Native fixture", h::Grant::allow, h::Access::control);
    CHECK(mount->execute(std::move(slot)).status == h::Status::ready);
    int calls = 0, reviews = 0;
    host.options.permission = [&](const auto& requested, const auto& review, const auto&) {
        ++reviews;
        return requested.name == "runtime.resize" && requested.arguments["argument"] == "2" &&
               review.reason.contains("test.plugin") && host.core.stats().workers == 1;
    };
    host.model->next = [&](const auto& req) -> a::ModelReply {
        switch (++calls) {
        case 1:
            CHECK(offered(req, "test.plugin"));
            return call("test.plugin", "broken");
        case 2:
            CHECK(req.messages.back().isError);
            return call("test.plugin", "request");
        case 3:
            CHECK(!req.messages.back().isError && req.messages.back().text == "1\nworkers=2");
            return {"resized"};
        default:
            CHECK(!offered(req, "test.plugin"));
            return {"removed"};
        }
    };
    a::Engine engine(host.model, host.registry, host.policy, host.options);
    auto session = engine.createSession("test", host.workspace);
    CHECK(engine.runMounted({session.id, "run"}, mount).result.get().text == "resized");
    CHECK(reviews == 1 && host.core.stats().workers == 2);
    CHECK(mount->execute(h::Remove{"test.plugin"}).status == h::Status::ready);
    CHECK(engine.runMounted({session.id, "continue"}, mount).result.get().text == "removed");
    CHECK(calls == 4 && a::pendingToolCalls(engine.session(session.id).messages).empty());
}

// Device-free process regression. Confirm the host sees the exact reviewed label, an altered
// control cannot be executed, and IDs from a prior transcript carry no authority on a new run.
void processReview() {
    for (bool changed : {false, true}) {
        Host host;
        int actions = 0, asked = 0, turn = 0;
        h::Config options;
        const h::Target target{42, 1001, "Editor"};
        h::Control button{"file/save", "button", "Save", "press"};
        options.target = target;
        options.observe = h::Grant::allow;
        options.act = h::Grant::ask;
        options.desktop.probe = [&](auto) -> h::Reading<h::Process> { return h::Process{target, 6}; };
        options.desktop.controls = [&](auto&, auto) -> h::Reading<std::vector<h::Control>> {
            return std::vector{button};
        };
        options.desktop.perform = [&](auto&, auto&, auto) -> h::Reading<void> {
            ++actions;
            return {};
        };
        host.options.permission = [&](const auto&, const auto& d, const auto&) {
            CHECK(d.reason.contains("Save") && d.reason.contains("Editor") &&
                  !d.reason.contains("file/save"));
            ++asked;
            if (changed)
                button.label = "Discard";
            return true;
        };
        host.model->next = [&](const auto& req) -> a::ModelReply {
            switch (++turn) {
            case 1:
                return call("process.inspect");
            case 2:
                CHECK(req.messages.back().text.contains("Save"));
                return call("process.act", "1.1");
            case 3:
                CHECK(req.messages.back().isError == changed);
                return {"first"};
            case 4:
                return call("process.act", "1.1");
            default:
                CHECK(req.messages.back().isError);
                return {"stale"};
            }
        };
        auto mount = std::make_shared<a::RuntimeMount>(host.core, host.loop, std::move(options));
        a::Engine engine(host.model, host.registry, host.policy, host.options);
        auto s = engine.createSession("test", host.workspace);
        CHECK(engine.runMounted({s.id, "save"}, mount).result.get().text == "first");
        CHECK(engine.runMounted({s.id, "again"}, mount).result.get().text == "stale");
        CHECK(actions == int(!changed) && asked == 1);
    }
}

// A durable run can proceed after an errored tool. A failed observation must not leave
// either the last visible control or a guessed control from an unreported result active.
void rejectedObservation() {
    for (bool oversized : {false, true}) {
        Host host;
        int scans = 0, actions = 0, turn = 0;
        h::Config config;
        const h::Target target{17, 123, "Editor"};
        config.target = target;
        config.max_bytes = 256;
        config.observe = config.act = h::Grant::allow;
        config.desktop.probe = [&](auto) -> h::Reading<h::Process> { return h::Process{target, 3}; };
        config.desktop.controls = [&](auto&, auto) -> h::Reading<std::vector<h::Control>> {
            ++scans;
            if (scans == 2 && !oversized)
                return std::unexpected(h::Fault::changed);
            return std::vector{h::Control{"save", "button", scans > 1 && oversized ? std::string(512, 'x')
                                                                                   : "Save", "press"}};
        };
        config.desktop.perform = [&](auto&, auto&, auto) -> h::Reading<void> {
            ++actions;
            return {};
        };
        host.model->next = [&](const auto& req) -> a::ModelReply {
            switch (++turn) {
            case 1:
                return call("process.inspect");
            case 2:
                CHECK(req.messages.back().text.contains("Save"));
                return call("process.inspect");
            case 3:
                CHECK(req.messages.back().isError);
                return call("process.act", oversized ? "2.1" : "1.1");
            default:
                CHECK(req.messages.back().isError);
                return {"expired"};
            }
        };
        auto mount = std::make_shared<a::RuntimeMount>(host.core, host.loop, std::move(config));
        a::Engine engine(host.model, host.registry, host.policy, host.options);
        auto session = engine.createSession("test", host.workspace);
        auto result = engine.runMounted({session.id, "read twice"}, mount).result.get();
        CHECK(actions == 0 && scans == 2 && result.text == "expired");
    }
}

// Cancellation reaches borrowed slot code while a separate session is denied the busy mount.
void cancellation() {
    Host host;
    std::promise<void> entered;
    std::atomic_bool stopped = false;
    auto mount = std::make_shared<a::RuntimeMount>(host.core, host.loop);
    CHECK(mount
              ->execute(h::Slot{{"test.wait", "Wait for cancellation"},
                                h::Grant::allow,
                                h::Access::none,
                                [&](const h::Invocation& job) {
                                    std::condition_variable_any signal;
                                    std::mutex mutex;
                                    std::unique_lock lock(mutex);
                                    entered.set_value();
                                    signal.wait_for(lock, job.stop, std::chrono::seconds(8),
                                                    [] { return false; });
                                    stopped = job.stop.stop_requested();
                                    return h::Reply{"done"};
                                }})
              .status == h::Status::ready);
    host.model->next = [](const auto&) { return call("test.wait"); };
    a::Engine engine(host.model, host.registry, host.policy, host.options);
    auto first = engine.createSession("test", host.workspace);
    auto other = engine.createSession("test", host.workspace);
    auto future = entered.get_future();
    auto run = engine.runMounted({first.id, "start"}, mount);
    CHECK(future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    auto conflict = engine.runMounted({other.id, "start"}, mount).result.get();
    auto observed = mount->execute(h::Observe{});
    auto denied = mount->execute(h::Remove{"test.wait"});
    run.cancel();
    CHECK(run.result.get().status == a::RunStatus::Cancelled && stopped);
    CHECK(conflict.errorCode == iiMultimodalAgent::ErrorCode::ModelInUse);
    CHECK(observed.snapshot && observed.snapshot->monitoring && denied.status == h::Status::busy);
    CHECK(mount->execute(h::Remove{"test.wait"}).status == h::Status::ready);
    CHECK(a::pendingToolCalls(engine.session(first.id).messages).empty());
}

// Durable runs must retain the pre-existing default economic gate and native input contract.
void inputsAndGate() {
    Host host;
    int calls = 0;
    host.options.decision.enabled = true;
    host.model->next = [&](const auto&) -> a::ModelReply {
        ++calls;
        return {"forbidden"};
    };
    auto mount = std::make_shared<a::RuntimeMount>(host.core, host.loop);
    a::Engine engine(host.model, host.registry, host.policy, host.options);
    auto s = engine.createSession("test", host.workspace);
    std::vector<h::Input> inputs{{h::Kind::text, "text/plain", "test"},
                                 {h::Kind::image, "image/png", "image"},
                                 {h::Kind::audio, "audio/wav", "audio"},
                                 {h::Kind::video, "video/mp4", "video"}};
    bool rejected = false;
    try {
        (void)a::withInputs({s.id}, inputs);
    } catch (const iiMultimodalAgent::Error&) {
        rejected = true;
    }
    CHECK(rejected);
    auto request = a::withInputs({s.id}, inputs, [](auto&) {
        return ii::json::Array{ii::json::Object{
            {"type", "image"}, {"mimeType", "image/png"}, {"data", "aW1hZ2U="}, {"timestamp_ms", 0}}};
    });
    CHECK(request.content.size() == 3 && request.content.front().object()["data"] == "aW1hZ2U=");
    auto result = engine.runMounted(request, mount).result.get();
    CHECK(result.status == a::RunStatus::Deferred && calls == 0);
    CHECK(engine.session(s.id).messages.empty());
}
} // namespace
int main(int argc, char** argv) try {
    
    if (argc == 2) {
        mountedPlugin(argv[1]);
        return 0;
    }
    mixedRun();
    permissions();
    controlProposal();
    processReview();
    rejectedObservation();
    cancellation();
    inputsAndGate();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
