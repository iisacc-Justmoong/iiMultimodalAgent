#include "../../src/Agent/Harness/Native.h"
#include <iostream>
#if defined(_WIN32)
#include <process.h>
#elif defined(__APPLE__) || defined(__linux__)
#include <unistd.h>
#endif

// Test a deliberately awkward process name, truncated data and the test process only. No UI calls.
int main() {
    using namespace ii::harness;
    const std::string line = "37 (test ) host) S 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 13 0 8429 0";
    auto value = native::parse_stat(37, line);
    if (!value || value->threads != 13 || value->target.birth != 8429 || value->target.name != "test ) host")
        return 1;
    if (native::parse_stat(39, line) || native::parse_stat(37, "37 (x) S") ||
        native::parse_stat(37, "37 (x) Z"))
        return 2;
    auto adapter = native_desktop();
    if (adapter.probe(0))
        return 3;
#if defined(CHECK_PID)
#if defined(_WIN32)
    auto pid = static_cast<std::uint32_t>(_getpid());
#else
    auto pid = static_cast<std::uint32_t>(getpid());
#endif
    auto self = adapter.probe(pid);
    if (!self || self->target.pid != pid || !self->target.birth || self->target.name.empty())
        return 4;
    auto repeat = adapter.probe(pid);
    if (!repeat || repeat->target != self->target)
        return 5;
#endif
    return 0;
}
