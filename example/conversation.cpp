#include <iiMultimodalAgent>
#include <iostream>

namespace agent = iiMultimodalAgent::agent;
using namespace agent::harness;

// A host can replace this planner with a local or remote model without granting native privileges.
int main() {
    ii::runtime::Runtime runtime;
    ii::runtime::EventLoop loop;
    Config host;
    host.inspect = Grant::allow;
    host.model = [](const Turn& turn) -> Decision {
        if (turn.step == 1)
            return Call{"runtime.inspect", ""};
        return Answer{std::get<Exchange>(turn.history.back()).result};
    };
    agent::RuntimeMount mount(runtime, loop, std::move(host));
    loop.poll();
    auto answer = mount.execute(Start{{Input{Kind::text, "text/plain", "Show the Core counters."}}});
    std::cout << answer.text << '\n';
    return answer.status == Status::completed ? 0 : 1;
}
