#pragma once
#include <iiJson/Document.h>
#include <string>

#include <iiMultimodalAgent/agent/DecisionGate.h>
#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent {
// Trusted host configuration/return data. Never decoded from model arguments.
IIMULTIMODALAGENT_EXPORT DecisionOptions decisionOptionsFromJson(const ii::json::Object&);
IIMULTIMODALAGENT_EXPORT ii::json::Object toJson(const DecisionReport&);
namespace detail {
DecisionCandidate decisionCandidate(const ToolCall&,std::string description = {});
bool decisionControl(const ToolDefinition&);
DecisionReport decide(const DecisionRequest&,const ToolContext&,const EventCallback&);
struct DeferredDecision {ii::json::Object report;};
}
}
