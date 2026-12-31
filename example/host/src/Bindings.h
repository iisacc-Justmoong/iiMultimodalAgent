#pragma once
#include <iiSDKCore/Runtime/Callbacks.h>

#include <string>

#include <iiMultimodalAgent/agent/RuntimeMount.h>
#include <iiAgentApplicationInterface>
#include <iiComputerUse>
#include <iiSDKCore/Runtime/TouchInput.h>
#include <iiMultimodalAgent/agent/Types.h>

namespace example {
/// Convert an event already selected by the host. This does not start a global input observer.
ii::harness::Input input(const ii::computer_use::MouseEvent& event);
/// Keep surface-relative touch geometry. Device identifiers are not sent to the model.
ii::harness::Input input(const ii::runtime::touch::TouchEvent& event);
/// Bind the application's own model (including ServiceModel) to a single serial conversation.
/// Video decoding belongs to the media owner. It may supply timestamped image frames explicitly.
using VideoFrames = iiMultimodalAgent::agent::VideoFrames;
ii::harness::Model model(iiMultimodalAgent::agent::Model& provider, std::string modelId, std::string contextId,
                         VideoFrames frames = {});
/// Pin one command and principal. The owner-thread application and provider must outlive the harness.
ii::harness::Slot command(iiAgentApplicationInterface::Runtime& application,
                          iiAgentApplicationInterface::AgentContext principal, ii::harness::Tool tool,
                          std::string object, std::string capability, ii::harness::Grant grant);
/// Wrap an owner-thread command for a durable Engine worker. Its event loop must be pumped
/// while the worker is running, and must outlive all outstanding work.
ii::harness::Slot onOwner(ii::runtime::EventLoop& loop, ii::harness::Slot command);
} // namespace example
