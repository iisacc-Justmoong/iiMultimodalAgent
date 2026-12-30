#pragma once
#include "Desktop.h"
#include <optional>
#include <string_view>

namespace ii::harness::native {
/// Platform implementations only retrieve OS metadata for the explicit process.
Reading<Process> probe(std::uint32_t pid);
/// No selection means read-only. With a selection, match the full native identity before acting.
Reading<std::vector<Control>> scan(const Target& target, const Control* selection, std::stop_token stop);
/// Parse only Linux proc stat metadata. Kept portable for recorded-input regression tests.
IIMULTIMODALAGENT_EXPORT Reading<Process> parse_stat(std::uint32_t pid, std::string_view line);
} // namespace ii::harness::native
