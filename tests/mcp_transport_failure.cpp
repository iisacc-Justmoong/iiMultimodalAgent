#include "../src/MCP/ClientTransport.h"
#include <QCoreApplication>
#include <cstdlib>
#include <exception>

namespace {
namespace mcp = iiMultimodalAgent::mcp;

// The worker exclusively owns this transport. Construction joins a failed
// worker before the caller reads the count, including a failed close().
class FaultyTransport final : public mcp::detail::ClientTransport {
public:
    explicit FaultyTransport(int &closes) : closes_(closes) {}
    void start() override { throw 41; }
    void send(const QByteArray &) override {}
    QList<mcp::detail::TransportEvent> poll() override { return {}; }
    void close() override { ++closes_; throw 42; }
private:
    int &closes_;
};

// Use the same protocol worker and startup handshake as the real transports.
struct FaultyClient final : mcp::Client {
    explicit FaultyClient(int &closes)
        : Client(std::make_unique<FaultyTransport>(closes), {}, {}) {}
};
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    // Give an exception escaping the I/O thread a distinct test exit code.
    std::set_terminate([] { std::_Exit(95); });
    int closes = 0;
    for (int attempt = 1; attempt <= 2; ++attempt) {
        try { FaultyClient client(closes); return 1; }
        catch (int error) { if (error != 41 || closes != attempt) return 2; }
        catch (...) { return 3; }
    }
    return 0;
}
