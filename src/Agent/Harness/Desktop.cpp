#include "Native.h"
#include <charconv>
#include <limits>
#if defined(IIAH_LINUX)
#include <fstream>
#include <cerrno>
#endif

namespace ii::harness::native {
// Linux comm can contain whitespace and ')' characters. Fields 20 and 22 follow the last ')'.
Reading<Process> parse_stat(std::uint32_t pid, std::string_view line) {
    auto prefix = std::to_string(pid) + " (";
    auto close = line.rfind(')');
    if (!pid || !line.starts_with(prefix) || close == std::string_view::npos || close <= prefix.size())
        return std::unexpected(Fault::failed);
    Process value{{pid, 0, std::string(line.substr(prefix.size(), close - prefix.size()))}, 0};
    line.remove_prefix(close + 1);
    for (int field = 3; field <= 22; ++field) {
        if (!line.starts_with(' '))
            return std::unexpected(Fault::failed);
        line.remove_prefix(1);
        auto part = line.substr(0, line.find_first_of(" \n"));
        if (part.empty())
            return std::unexpected(Fault::failed);
        if (field == 3 && (part == "Z" || part == "X"))
            return std::unexpected(Fault::changed);
        if (field == 20 || field == 22) {
            std::uint64_t n = 0;
            auto end = part.data() + part.size();
            auto result = std::from_chars(part.data(), end, n);
            if (result.ec != std::errc{} || result.ptr != end || n == 0)
                return std::unexpected(Fault::failed);
            if (field == 22)
                value.target.birth = n;
            else if (n <= std::numeric_limits<std::uint32_t>::max())
                value.threads = static_cast<std::uint32_t>(n);
            else
                return std::unexpected(Fault::failed);
        }
        line.remove_prefix(part.size());
    }
    return value;
}

#if defined(IIAH_LINUX)
// procfs supplies the creation tick without reading another process's memory or command line.
Reading<Process> probe(std::uint32_t pid) {
    if (!pid)
        return std::unexpected(Fault::unavailable);
    std::ifstream file("/proc/" + std::to_string(pid) + "/stat", std::ios::binary);
    if (!file)
        return std::unexpected(errno == EACCES ? Fault::denied : Fault::unavailable);
    std::string data(4096, '\0');
    file.read(data.data(), static_cast<std::streamsize>(data.size()));
    data.resize(static_cast<std::size_t>(file.gcount()));
    return parse_stat(pid, data);
}
#elif !defined(IIAH_MAC) && !defined(IIAH_WINDOWS)
Reading<Process> probe(std::uint32_t) {
    return std::unexpected(Fault::unavailable);
}
#endif
} // namespace ii::harness::native
namespace ii::harness {
// Capability availability is explicit. Restricted platforms can inject app-owned semantic adapters.
Desktop native_desktop() {
    Desktop desktop{native::probe, {}, {}};
#if defined(IIAH_MAC) || defined(IIAH_WINDOWS) || defined(IIAH_ATSPI)
    desktop.controls = [](const Target& target, std::stop_token stop) {
        return native::scan(target, nullptr, stop);
    };
    desktop.perform = [](const Target& target, const Control& control,
                         std::stop_token stop) -> Reading<void> {
        if (control.verb.empty())
            return std::unexpected(Fault::denied);
        auto value = native::scan(target, &control, stop);
        if (!value)
            return std::unexpected(value.error());
        return {};
    };
#endif
    return desktop;
}
} // namespace ii::harness
