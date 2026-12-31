#pragma once

#include <string>
#include <vector>

#include <iiMultimodalAgent/mcp/Client.h>

namespace iiMultimodalAgent::mcp::detail {
struct TransportEvent {
    std::string message;
    std::string requestKey;
    std::exception_ptr error;
    bool sessionExpired = false;
};
// Owned by the protocol worker. All methods and endpoint lifetimes stay on it.
class ClientTransport {
public:
    virtual ~ClientTransport() = default;
    virtual void start() = 0;
    virtual void send(const std::string&) = 0;
    virtual std::vector<TransportEvent> poll() = 0;
    virtual void close() = 0;
    virtual void reset() { throw Error(ErrorCode::RuntimeUnavailable, "Transport cannot reconnect"); }
    virtual std::string diagnostics() const { return {}; }
};
std::unique_ptr<ClientTransport> stdioTransport(StdioOptions);
}
