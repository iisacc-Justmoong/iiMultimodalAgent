#pragma once
#include <iiJson/Document.h>

#include <iiMultimodalAgent/agent/Harness.h>
#include <iiMultimodalAgent/agent/CorePlugin.h>
#include <iiMultimodalAgent/agent/Extensions.h>
#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent {
/// The public agent namespace and the original host API share every protocol type.
namespace harness = ::ii::harness;
/// The module owns one native mount type. Engine::runMounted borrows it for one explicit run.
/// It is never copied into authentication data, a transcript, a fork or a queued hook wake.
using RuntimeMount = ii::harness::RuntimeMount;
using VideoFrames = std::function<ii::json::Array(const ii::harness::Input&)>;
/// Compose a validated batch into a request by value. The host supplies timestamped frames
/// for videos. Text events retain their kind and MIME type. No resource or device is opened.
[[nodiscard]] IIMULTIMODALAGENT_EXPORT RunRequest withInputs(RunRequest request,
                                                             std::span<const ii::harness::Input> inputs,
                                                             VideoFrames video = {});
} // namespace iiMultimodalAgent::agent
