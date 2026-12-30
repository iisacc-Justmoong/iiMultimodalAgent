#include <iiAgentHarness>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <deque>

using namespace ii::harness;
#define CHECK(...)                                                                                           \
    do {                                                                                                     \
        if (!(__VA_ARGS__))                                                                                  \
            throw std::runtime_error(#__VA_ARGS__);                                                          \
    } while (false)

namespace {
// A deterministic model still exercises every dispatch, authorization and result boundary.
Model script(std::deque<Decision> replies) {
    return [queue = std::move(replies)](const Turn&) mutable -> Decision {
        CHECK(!queue.empty());
        auto next = std::move(queue.front());
        queue.pop_front();
        return next;
    };
}

Start prompt() {
    return Start{{Input{Kind::text, "text/plain", "please run"}}};
}

// Real borrowed Core endpoints must survive mount teardown. No background polling is needed.
void lifecycle() {
    ii::runtime::Runtime runtime({.workers = 1, .capacity = 8});
    ii::runtime::EventLoop loop;
    auto before = loop.stats().pending;
    {
        Config config;
        config.inspect = Grant::allow;
        config.coalesce = std::chrono::nanoseconds(1);
        config.resize = Grant::ask;
        config.max_workers = 2;
        config.model = script({Call{"runtime.inspect", ""}, Call{"runtime.resize", "2"}, Answer{"done"}});
        Harness h(runtime, loop, std::move(config));
        CHECK(loop.poll() > 0);
        auto initial = h.execute(Observe{});
        CHECK(initial.snapshot && initial.snapshot->samples > 0);
        CHECK(runtime.post([] {}));
        CHECK(runtime.wait_idle());
        CHECK(loop.poll() > 0);
        auto update = h.execute(Observe{});
        CHECK(update.snapshot->samples > initial.snapshot->samples);
        CHECK(update.snapshot->stats.executed == 1);
        auto first = h.execute(prompt());
        CHECK(first.status == Status::waiting && first.pending);
        CHECK(first.pending->call.argument == "2" && runtime.stats().workers == 1);
        CHECK(h.execute(prompt()).status == Status::busy);
        CHECK(h.execute(Resolve{{}, true}).status == Status::stale);
        auto result = h.execute(Resolve{first.pending->ticket, true});
        CHECK(result.status == Status::completed && result.text == "done");
        CHECK(runtime.stats().workers == 2);
        CHECK(h.execute(Resolve{first.pending->ticket, true}).status == Status::stale);
    }
    CHECK(loop.stats().pending == before);
    CHECK(runtime.post([] {}));
    CHECK(runtime.wait_idle());
}

// Only the exact observed application/control pair may survive a human review.
void process_guard() {
    for (int mutation = 0; mutation != 4; ++mutation) {
        ii::runtime::Runtime runtime;
        ii::runtime::EventLoop loop;
        Target app{41, 123, "sample"};
        int actions = 0;
        Control button{"window/1", "button", "Save", "press"};
        Config config;
        config.target = app;
        config.observe = Grant::allow;
        config.act = Grant::ask;
        config.desktop.probe = [&](std::uint32_t pid) -> Reading<Process> {
            CHECK(pid == 41);
            return Process{app, 2};
        };
        config.desktop.controls = [&](const Target&, std::stop_token) -> Reading<std::vector<Control>> {
            return std::vector{button};
        };
        config.desktop.perform = [&](const Target& t, const Control& c, std::stop_token) -> Reading<void> {
            CHECK(t == app && c == button);
            ++actions;
            return {};
        };
        config.model = script({Call{"process.inspect", ""}, Call{"process.act", "1.1"}, Answer{"saved"}});
        Harness h(runtime, loop, std::move(config));
        auto first = h.execute(prompt());
        CHECK(first.status == Status::waiting && first.pending->control->label == "Save");
        CHECK(actions == 0);
        if (mutation == 1)
            ++app.birth;
        if (mutation == 2)
            button.label = "Discard";
        if (mutation == 3)
            button.key = "window/2";
        auto end = h.execute(Resolve{first.pending->ticket, true});
        CHECK(end.status == (mutation ? Status::stale : Status::completed));
        CHECK(actions == (mutation ? 0 : 1));
    }
}

// A plug-in may request a change but cannot inherit or mint host authority.
void extensions() {
    ii::runtime::Runtime runtime({.workers = 1, .capacity = 8});
    ii::runtime::EventLoop loop;
    Config config;
    config.inspect = Grant::allow;
    config.coalesce = std::chrono::nanoseconds(1);
    config.resize = Grant::ask;
    config.max_workers = 2;
    config.model = script({Call{"vendor.tune", "now"}, Answer{"ok"}, Call{"vendor.tune", "again"}});
    Harness h(runtime, loop, std::move(config));
    int calls = 0;
    Slot tune{
        {"vendor.tune", "Suggest a worker count"}, Grant::allow, Access::control, [&](const Invocation& job) {
            CHECK(job.snapshot && job.snapshot->stats.workers == 1 && job.argument == "now");
            ++calls;
            return Reply{"suggested", 2};
        }};
    CHECK(h.execute(tune).status == Status::ready);
    CHECK(h.execute(tune).status == Status::invalid);
    auto pending = h.execute(prompt());
    CHECK(pending.status == Status::waiting && pending.pending->origin == "vendor.tune");
    CHECK(h.execute(Remove{"vendor.tune"}).status == Status::busy);
    CHECK(calls == 1 && runtime.stats().workers == 1);
    CHECK(h.execute(Resolve{pending.pending->ticket, true}).status == Status::completed);
    CHECK(calls == 1 && runtime.stats().workers == 2);
    CHECK(h.execute(Remove{"vendor.tune"}).status == Status::ready);
    CHECK(h.execute(prompt()).status == Status::denied);
}
} // namespace
int main() try {
    lifecycle();
    process_guard();
    extensions();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
