#include <iiAgentHarness>

// Load a separate native module through the public Core ABI, never from a model-selected path.
int main(int argc, char** argv) {
    using namespace ii::harness;
    if (argc != 2)
        return 1;
    ii::runtime::Runtime core({.workers = 1, .capacity = 4});
    ii::runtime::EventLoop loop;
    Config config;
    config.max_workers = 2;
    config.inspect = Grant::allow;
    config.resize = Grant::ask;
    config.model = [](const Turn& turn) -> Decision {
        if (turn.step == 1)
            return Call{"test.plugin", std::get<std::vector<Input>>(turn.history.back()).front().data};
        return Answer{std::get<Exchange>(turn.history.back()).result};
    };
    Harness agent(core, loop, config);
    auto install = [&](Access access) {
        auto plugin = ii::plugin::Plugin::load(argv[1]);
        return plugin &&
               agent.execute(core_slot(std::move(*plugin), "Test extension", Grant::allow, access)).status ==
                   Status::ready;
    };
    auto ask = [&](std::string text) {
        return agent.execute(Start{{Input{Kind::text, "text/plain", std::move(text)}}});
    };
    if (!install(Access::none) || ask("private").text != "1" || ask("private").text != "2")
        return 2;
    if (ask("broken").status != Status::failed)
        return 3;
    if (agent.execute(Remove{"test.plugin"}).status != Status::ready || !install(Access::control))
        return 4;
    auto pending = ask("request");
    if (!pending.pending || pending.pending->origin != "test.plugin" || core.stats().workers != 1)
        return 5;
    if (agent.execute(Resolve{pending.pending->ticket, true}).text != "1\nworkers=2" ||
        core.stats().workers != 2)
        return 6;
    return 0;
}
