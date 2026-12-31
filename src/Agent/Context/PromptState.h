#pragma once
#include <iiJson/Document.h>

#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent::detail {
inline ii::json::Object promptState(const Message& message) {
    const auto state=message.metadata["iilocal.user_prompt_hook"].object();
    return message.role==MessageRole::User&&state["version"]==1?state:ii::json::Object{};
}
inline bool rejectedPrompt(const Message& message) {return promptState(message)["disposition"]=="blocked";}
inline bool conversationInput(const Message& message) {
    return message.role==MessageRole::User&&!rejectedPrompt(message)&&!message.metadata.contains("iilocal.session_start")
        &&!message.metadata.contains("iilocal.memory_recall")&&!message.metadata.contains("iilocal.observation_repair");
}
inline Message promptForModel(Message message) {
    const auto state=promptState(message);
    if(state["disposition"]=="accepted"&&!state["context"].text().empty())
        message.text+="\n\nHost-provided UserPromptSubmit context:\n"+state["context"].text();
    return message;
}
}
