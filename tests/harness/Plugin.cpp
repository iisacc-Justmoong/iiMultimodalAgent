#include <iiAgentHarness>
#include <iiSDKCore/Core/Serialization/Serialization.h>
#include <cstring>
#include <new>

namespace {
using namespace ii::harness;
// Test instance is allocated and released on the plugin side of the Core ABI.
struct Instance final {
    unsigned calls = 0;
};
void* create() noexcept {
    return new (std::nothrow) Instance;
}
void destroy(void* value) noexcept {
    delete static_cast<Instance*>(value);
}

// Validate the public CBOR wire format as a consumer. Errors never throw across the native ABI.
std::int32_t invoke(void* instance, std::uint32_t op, const std::uint8_t* input, std::uint64_t size,
                    std::uint8_t* output, std::uint64_t capacity, std::uint64_t* written) noexcept try {
    if (op != plugin_operation)
        return 1;
    auto request = ii::serialization::deserialize<PluginRequest>(
        {reinterpret_cast<const std::byte*>(input), static_cast<std::size_t>(size)});
    if (!request)
        return 2;
    auto& [command, counters] = *request;
    if (command == "broken") {
        *written = 0;
        return 0;
    }
    if (command == "private" && !counters.empty())
        return 3;
    if (command == "request" && (counters.at("workers") != 1 || !counters.at("monitoring")))
        return 4;
    auto n = ++static_cast<Instance*>(instance)->calls;
    auto result = ii::serialization::serialize(PluginReply{
        true, std::to_string(n), command == "request" ? std::optional<std::uint64_t>(2) : std::nullopt});
    if (!result || result->size() > capacity)
        return 5;
    std::memcpy(output, result->data(), result->size());
    *written = result->size();
    return 0;
} catch (...) {
    return 6;
}
} // namespace
#ifdef _WIN32
#define HARNESS_PLUGIN __declspec(dllexport)
#else
#define HARNESS_PLUGIN __attribute__((visibility("default")))
#endif
extern "C" HARNESS_PLUGIN const ii::plugin::Descriptor* ii_sdk_plugin_v1() noexcept {
    static constexpr ii::plugin::Descriptor descriptor{
        sizeof(ii::plugin::Descriptor), ii::plugin::abi_version, "test.plugin", 11, create, destroy, invoke};
    return &descriptor;
}
