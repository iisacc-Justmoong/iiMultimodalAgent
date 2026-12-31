#pragma once
#include <iiJson/Document.h>
#include <string>

#include <iiMultimodalAgent/agent/CommandHooks.h>
namespace iiMultimodalAgent::agent::detail {
struct PromptHook {std::string prompt,model;bool agent=false;};
struct PromptHookResult {HookResult result;Usage usage;std::string model;ii::json::Object details;bool cancelled=false;};
ii::json::Object hookDecisionSchema();
PromptHookResult evaluatePromptHook(const PromptHook&,const HookInput&,const std::string&,
    const CommandHookOptions&,int timeoutMs,const CancellationToken&,const std::function<void()>& started);
}
