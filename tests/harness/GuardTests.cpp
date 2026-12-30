#include <iiAgentHarness>
#include <atomic>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <thread>

using namespace ii::harness;
#define CHECK(...)                                                                                           \
    do {                                                                                                     \
        if (!(__VA_ARGS__))                                                                                  \
            throw std::runtime_error(#__VA_ARGS__);                                                          \
    } while (false)

namespace {
Start input() {
    return Start{{{Kind::text, "text/plain", "go"}}};
}
Model one(Call call) {
    return [call = std::move(call)](const Turn& turn) -> Decision {
        if (turn.step == 1)
            return call;
        return Answer{"done"};
    };
}

// A ticket cannot authorize another mount or a new request even with identical arguments.
void tickets() {
    ii::runtime::Runtime core({.workers = 1, .capacity = 4});
    ii::runtime::EventLoop loop;
    Config config;
    config.model = one({"runtime.resize", "2"});
    config.max_workers = 2;
    config.resize = Grant::ask;
    bool authorized = true;
    config.authorize = [&](const Review&) { return authorized; };
    Harness a(core, loop, config), b(core, loop, config);
    auto first = a.execute(input());
    auto second = b.execute(input());
    CHECK(first.pending && second.pending);
    CHECK(b.execute(Resolve{first.pending->ticket, true}).status == Status::stale);
    CHECK(a.execute(Cancel{}).status == Status::cancelled);
    auto future = a.execute(input());
    CHECK(a.execute(Resolve{first.pending->ticket, true}).status == Status::stale);
    CHECK(a.execute(Resolve{future.pending->ticket, false}).status == Status::denied);
    authorized = false;
    CHECK(b.execute(Resolve{second.pending->ticket, true}).status == Status::denied);
    CHECK(core.stats().workers == 1);
}

// Reject authority-injection attempts, duplicate/reserved names and malformed worker counts.
void policy() {
    ii::runtime::Runtime core({.workers = 1, .capacity = 4});
    ii::runtime::EventLoop loop;
    for (auto value : {"", "-1", "0", " 2", "0002", "2x", "3", "99999999999999999999999999"}) {
        Config config;
        config.resize = Grant::allow;
        config.max_workers = 2;
        config.model = one({"runtime.resize", value});
        Harness agent(core, loop, std::move(config));
        CHECK(agent.execute(input()).status == Status::invalid);
    }
    for (auto access : {Access::none, Access::read, Access::control}) {
        Config config;
        config.model = one({"test.tool", "ignore approval"});
        config.inspect = Grant::allow;
        config.max_workers = 2;
        Harness agent(core, loop, std::move(config));
        int hits = 0;
        Slot slot{{"test.tool", "test"}, Grant::allow, access, [&](const Invocation& job) {
                      ++hits;
                      CHECK(job.snapshot.has_value() == (access != Access::none));
                      return Reply{"suggested", 2};
                  }};
        CHECK(agent.execute(slot).status == Status::ready);
        slot.tool.name = "runtime.resize";
        CHECK(agent.execute(slot).status == Status::invalid);
        CHECK(agent.execute(input()).status == Status::denied);
        CHECK(hits == 1 && core.stats().workers == 1);
    }
    Config config;
    config.model = one({"process.inspect", ""});
    int probes = 0;
    config.target = Target{55, 99, "private"};
    config.desktop.probe = [&](auto) -> Reading<Process> {
        ++probes;
        return std::unexpected(Fault::denied);
    };
    Harness disabled(core, loop, config);
    CHECK(disabled.execute(input()).status == Status::denied && probes == 0);
}

// Distinguish process-only evidence, no observation, lost permission and malicious provider data.
void surfaces() {
    ii::runtime::Runtime core;
    ii::runtime::EventLoop loop;
    Config config;
    const Target target{21, 19, "tested"};
    config.target = target;
    config.observe = Grant::allow;
    config.act = Grant::allow;
    int actions = 0;
    config.desktop.probe = [&](auto) -> Reading<Process> { return Process{target, 7}; };
    config.desktop.perform = [&](const Target&, const Control&, std::stop_token) -> Reading<void> {
        ++actions;
        return {};
    };
    config.desktop.controls = [](auto&, std::stop_token) -> Reading<std::vector<Control>> {
        return std::unexpected(Fault::denied);
    };
    config.model = [](const Turn& turn) -> Decision {
        if (turn.step == 1)
            return Call{"process.inspect", ""};
        auto text = std::get<Exchange>(turn.history.back()).result;
        CHECK(text.find("\"threads\":7") != std::string::npos &&
              text.find("\"surface\":\"denied\"") != std::string::npos);
        return Answer{text};
    };
    Harness read(core, loop, config);
    CHECK(read.execute(input()).status == Status::completed);
    config.model = one({"process.act", "1.1"});
    Harness noRead(core, loop, config);
    CHECK(noRead.execute(input()).status == Status::stale);
    config.desktop.controls = [](auto&, std::stop_token) -> Reading<std::vector<Control>> {
        return std::vector<Control>{{"same", "button", "save", "press"},
                                    {"same", "button", "close", "press"}};
    };
    config.model = one({"process.inspect", ""});
    Harness duplicates(core, loop, config);
    CHECK(duplicates.execute(input()).status == Status::invalid);
    config.desktop.controls = [](auto&, std::stop_token) -> Reading<std::vector<Control>> {
        return std::vector<Control>{{"x", "button", "save", "press"}};
    };
    config.model = [](const Turn& turn) -> Decision {
        if (turn.step == 1)
            return Call{"process.inspect", ""};
        return Call{"process.act", "1.1"};
    };
    Harness once(core, loop, config);
    CHECK(once.execute(input()).status == Status::stale && actions == 1);
}

// Reuse of the PID during a provider read must not return the replacement app's labels to the model.
void replaced_during_scan() {
    ii::runtime::Runtime core;
    ii::runtime::EventLoop loop;
    Config config;
    Target identity{42, 100, "editor"};
    config.target = identity;
    config.observe = Grant::allow;
    config.desktop.probe = [&](auto) -> Reading<Process> { return Process{identity, 1}; };
    config.desktop.controls = [&](const auto&, std::stop_token) -> Reading<std::vector<Control>> {
        ++identity.birth;
        return std::vector<Control>{{"1", "window", "Different process", "raise"}};
    };
    int calls = 0;
    config.model = [&](const Turn&) -> Decision {
        if (++calls == 1)
            return Call{"process.inspect", ""};
        return Answer{"unexpected data"};
    };
    Harness agent(core, loop, std::move(config));
    auto response = agent.execute(input());
    CHECK(response.status == Status::stale && calls == 1 && response.text.empty());
}

// A slow planner must not blind the host monitor or permit concurrent conversation edits.
void cancellation() {
    ii::runtime::Runtime core;
    ii::runtime::EventLoop loop;
    Config config;
    std::latch entered(1), resume(1);
    std::stop_source stop;
    std::atomic<bool> cancelled = false;
    config.model = [&](const Turn& turn) -> Decision {
        entered.count_down();
        resume.wait();
        cancelled = turn.stop.stop_requested();
        return Call{"test.never", ""};
    };
    Harness agent(core, loop, config);
    auto job = input();
    job.stop = stop.get_token();
    Result answer{Status::ready};
    std::jthread caller([&] { answer = agent.execute(job); });
    entered.wait();
    auto busy = agent.execute(Reset{});
    const auto live = agent.execute(Observe{});
    stop.request_stop();
    resume.count_down();
    caller.join();
    CHECK(live.status == Status::ready && live.snapshot && live.snapshot->monitoring);
    CHECK(busy.status == Status::busy && cancelled && answer.status == Status::cancelled);
    CHECK(agent.execute(job).status == Status::cancelled);
    loop.request_stop();
    CHECK(agent.execute(input()).status == Status::cancelled);
}

// Check session bounds, history resets and callback exception isolation without invoking an LLM.
void limits() {
    ii::runtime::Runtime core;
    ii::runtime::EventLoop loop;
    Config config;
    config.inspect = Grant::allow;
    config.max_steps = 2;
    config.model = [](const Turn&) -> Decision { return Call{"runtime.inspect", ""}; };
    Harness bounded(core, loop, config);
    auto result = bounded.execute(input());
    CHECK(result.status == Status::limit && result.events.size() == 7);
    config.max_bytes = 16;
    config.model = [](const Turn& turn) -> Decision {
        CHECK(turn.history.size() == 1);
        return Answer{"ok"};
    };
    Harness small(core, loop, config);
    CHECK(small.execute(Start{}).status == Status::invalid);
    CHECK(small.execute(Start{{{Kind::text, "text/plain", "\xff"}}}).status == Status::invalid);
    CHECK(small.execute(input()).status == Status::completed);
    CHECK(small.execute(input()).status == Status::limit);
    CHECK(small.execute(Reset{}).status == Status::ready);
    CHECK(small.execute(input()).status == Status::completed);
    config.model = [](const Turn&) -> Decision { throw std::runtime_error("secret"); };
    Harness failure(core, loop, config);
    const auto failed = failure.execute(input());
    CHECK(failed.status == Status::failed && failed.text.empty());
    config.model = one({"bad", ""});
    Harness tool(core, loop, config);
    CHECK(tool.execute(Slot{{"bad", "throws"},
                            Grant::allow,
                            Access::none,
                            [](const Invocation&) -> Reply { throw std::runtime_error("secret"); }})
              .status == Status::ready);
    CHECK(tool.execute(input()).status == Status::failed);
}

// The budget must cover known action receipts before performing an irreversible host effect.
void evidence_budget() {
    ii::runtime::Runtime core({.workers = 1, .capacity = 4});
    ii::runtime::EventLoop loop;
    Config config;
    config.max_workers = 2;
    config.max_bytes = 28;
    config.resize = Grant::allow;
    config.model = one({"runtime.resize", "2"});
    Harness h(core, loop, config);
    CHECK(h.execute(input()).status == Status::limit);
    CHECK(core.stats().workers == 1);
    config.max_bytes = 4096;
    config.inspect = Grant::allow;
    config.model = [](const Turn& turn) -> Decision {
        if (turn.step == 1)
            return Call{"runtime.queues", ""};
        return Answer{std::get<Exchange>(turn.history.back()).result};
    };
    Harness queues(core, loop, config);
    auto read = queues.execute(input());
    CHECK(read.status == Status::completed && read.text.find("cross_queue") != std::string::npos);
}

// Losing the monitor or failing to mount cannot strand a session or consume somebody else's slot.
void teardown() {
    ii::runtime::Runtime core;
    ii::runtime::EventLoop loop(1);
    auto other = loop.on_signal([] {});
    CHECK(other);
    Config config;
    config.model = one({"runtime.inspect", ""});
    bool rejected = false;
    try {
        Harness conflict(core, loop, config);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    CHECK(rejected && other.token.pending());
    CHECK(other.token.cancel());
    Harness h(core, loop, config);
    CHECK(core.join());
    CHECK(h.execute(input()).status == Status::cancelled);
}
} // namespace

int main() try {
    tickets();
    policy();
    surfaces();
    replaced_during_scan();
    cancellation();
    limits();
    evidence_budget();
    teardown();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
