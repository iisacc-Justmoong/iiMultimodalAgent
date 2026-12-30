#pragma once
#include "Native.h"
#include <gio/gio.h>
#include <memory>

namespace ii::harness::native::atspi {
/// Only unique bus names may become control owners. Registry names are used for discovery.
struct Address final {
    std::string owner, path;
};
using Value = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
/// The transport consumes floating parameters and returns a checked, owned reply or null.
using Query = std::function<Value(const Address&, const char*, const char*, GVariant*, const char*)>;
/// Resolve a bounded semantic tree through an explicit transport. Caller verifies PID on entry.
/// A matching action rechecks the OS process and bus owner immediately before dispatch.
Reading<std::vector<Control>> traverse(const Query& query, const Target& app, const Control* selection,
                                       std::stop_token stop = {});
} // namespace ii::harness::native::atspi
