#pragma once
#include "Harness.h"

namespace ii::harness {
/// Compatibility contracts only. Locators are opaque and never opened by this library.
struct McpMount final {
    std::string server, transport, locator;
};
struct SkillMount final {
    std::string name, revision, locator;
};
struct InstructionMount final {
    std::string scope, revision, locator;
};
using MountSpec = std::variant<McpMount, SkillMount, InstructionMount>;
/// Future adapters return proposals, never active grants or executable authority.
struct Contribution final {
    std::vector<Tool> tools;
    std::vector<Input> context;
};
/// A future host may own a provider per source. No provider, discovery, transport or loader is installed.
using MountPort = std::function<Reading<Contribution>(const MountSpec&, std::stop_token)>;
} // namespace ii::harness
