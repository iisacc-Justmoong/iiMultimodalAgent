// Direct header paths and the old umbrella must forward to the same classes.
// This consumer is also linked through the installed compatibility target.
#include <iiAgentHarness>
#include <iiAgentHarness/Harness.h>
#include <iiAgentHarness/Desktop.h>
#include <iiAgentHarness/Extensions.h>
#include <iiAgentHarness/CorePlugin.h>
#include <iiMultimodalAgent/agent/RuntimeMount.h>
#include <type_traits>

namespace a = iiMultimodalAgent::agent;
static_assert(std::is_same_v<ii::harness::Harness, a::RuntimeMount>);
static_assert(std::is_same_v<ii::harness::Slot, a::harness::Slot>);
static_assert(IIAGENTHARNESS_NATIVE_SURFACE == IIMULTIMODALAGENT_NATIVE_SURFACE);

// A value constructed under the previous spelling is observed through the new public API.
int main() {
    ii::runtime::Runtime core({.workers = 1, .capacity = 4});
    ii::runtime::EventLoop loop;
    ii::harness::Harness original(core, loop);
    a::RuntimeMount& same = original;
    const auto result = same.execute(a::harness::Observe{});
    return result.snapshot && result.snapshot->stats.workers == 1 ? 0 : 1;
}
