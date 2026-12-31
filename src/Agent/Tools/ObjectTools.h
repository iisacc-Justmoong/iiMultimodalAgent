#pragma once
#include <iiSDKCore/Runtime/Callbacks.h>


#include <iiJson/Document.h>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent {
using ObjectToolHandler = std::function<ToolResult(const ii::json::Object&, const ToolContext&)>;
// Bind on the host dispatch thread. Capture only explicitly authorized data.
// Destruction of the scope retires dispatches which have not started.
// The callback runs on that thread and should only read state or enqueue work.
// A cancelled/timed-out queued callback is skipped. A callback already executing
// cannot be undone; a timeout reports whether dispatch started. Never auto-retry it.
IIMULTIMODALAGENT_EXPORT Tool objectTool(ii::runtime::CallbackScope& owner, ToolDefinition, ObjectToolHandler,
                                 int timeoutMs = 10000);
}
