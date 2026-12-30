#pragma once
#include "Harness.h"
#include <iiSDKCore/Plugin/Plugin.h>
#include <tuple>

namespace ii::harness {
/// Wire v1 over ii_sdk_plugin_v1. Use Core serialization to encode/decode the CBOR tuples.
/// Request = (argument, counters); response = (success, result, optional requested worker count).
using PluginRequest = std::tuple<std::string, Counters>;
using PluginReply = std::tuple<bool, std::string, std::optional<std::uint64_t>>;
inline constexpr std::uint32_t plugin_operation = 0x49414801;
/// Transfer a host-verified Core plugin into a slot. Its identifier becomes the tool name.
/// Only the host can select/load native code. The slot keeps the module loaded until last release.
[[nodiscard]] IIMULTIMODALAGENT_EXPORT Slot core_slot(plugin::Plugin extension, std::string description,
                                                      Grant grant, Access access);
} // namespace ii::harness
