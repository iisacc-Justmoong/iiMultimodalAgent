#pragma once
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include <set>

#include <iiMultimodalAgent/agent/Types.h>
#include <algorithm>

namespace iiMultimodalAgent::agent::detail {
// Incremental transcript validation; appending a result does not scan the full history.
class ProtocolState {
public:
    void check(const Message& m) const {
        auto require = [](bool ok, const char* message) { if (!ok) throw Error(ErrorCode::ProtocolError, std::string(message)); };
        require(!m.id.empty() && !messageIds.contains(m.id), "Missing or duplicate message ID");
        if (m.role == MessageRole::Tool) {
            require(m.toolCalls.empty() && !m.toolCallId.empty(), "Invalid tool result");
            require(std::any_of(pending.begin(), pending.end(), [&](const auto& c) { return c.id == m.toolCallId; }), "Unmatched or duplicate tool result");
        } else {
            require(pending.empty(), "Tool results must precede the next message");
            require(m.toolCallId.empty(), "Non-tool message has a tool result ID");
            require(m.role == MessageRole::Assistant || m.toolCalls.empty(), "Only assistants may request tools");
            require(!ii::core::trim_ascii(m.text).empty() || !m.toolCalls.empty() || !m.content.empty(), "Empty transcript message");
            std::set<std::string> inMessage;
            for (const auto& c : m.toolCalls) {
                require(!c.id.empty() && !c.name.empty() && !callIds.contains(c.id) && !inMessage.contains(c.id), "Missing or reused tool call ID");
                inMessage.insert(c.id);
            }
        }
    }
    void accept(const Message& m) {
        check(m); messageIds.insert(m.id);
        if (m.role == MessageRole::Tool) {
            pending.erase(std::find_if(pending.begin(), pending.end(), [&](const auto& c) { return c.id == m.toolCallId; }));
        } else for (const auto& c : m.toolCalls) { callIds.insert(c.id); pending.push_back(c); }
    }
    std::vector<ToolCall> pending;
private:
    std::set<std::string> messageIds, callIds;
};
}
