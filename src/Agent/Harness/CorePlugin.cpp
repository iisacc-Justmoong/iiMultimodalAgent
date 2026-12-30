#include "CorePlugin.h"
#include <iiSDKCore/Core/Serialization/Serialization.h>
#include <limits>

namespace ii::harness {
// Bound all binary transfers. The host side converts native errors to a failed tool, never a retry.
Slot core_slot(plugin::Plugin extension, std::string description, Grant grant, Access access) {
    Tool tool{extension.identifier(), std::move(description)};
    return {std::move(tool), grant, access,
            [owner = std::make_shared<plugin::Plugin>(std::move(extension))](const Invocation& job) -> Reply {
                const Reply failure{"plugin protocol error", {}, false};
                PluginRequest request{job.argument,
                                      job.snapshot ? runtime_counters(*job.snapshot) : Counters{}};
                auto input = serialization::serialize(request);
                if (!input || job.stop.stop_requested())
                    return failure;
                auto bytes = owner->invoke({plugin_operation, std::move(*input), 65536});
                if (!bytes)
                    return failure;
                auto decoded = serialization::deserialize<PluginReply>(*bytes);
                if (!decoded)
                    return failure;
                auto& [success, text, workers] = *decoded;
                if (workers && *workers > std::numeric_limits<std::size_t>::max())
                    return failure;
                return {std::move(text), workers, success};
            }};
}
} // namespace ii::harness
