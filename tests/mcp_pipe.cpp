#include <iiMultimodalAgent/mcp/Server.h>
#include <QCoreApplication>
#include <fcntl.h>
#include <future>
#include <iostream>
#include <poll.h>
#include <unistd.h>

namespace {
// The client closes the output reader after one response. Both borrowed
// descriptors must still belong to the caller when the connection retires.
bool exercisePipe(bool alreadyProtected) {
    int input[2], output[2];
    if (::pipe(input) || ::pipe(output)) return false;
    // Darwin records the first successful write in F_GETFL. Prime and drain
    // the output before measuring the owner's full flags for comparison.
    char prime{};
    if (::write(output[1], &prime, 1) != 1 || ::read(output[0], &prime, 1) != 1) return false;
#if defined(__APPLE__) && defined(F_SETNOSIGPIPE)
    if (::fcntl(output[1], F_SETNOSIGPIPE, int(alreadyProtected))) return false;
#endif
    const int inFlags = ::fcntl(input[0], F_GETFL);
    const int outFlags = ::fcntl(output[1], F_GETFL);
    int retired = 0;
    auto worker = std::async(std::launch::async, [&] {
        iiMultimodalAgent::mcp::ServerOptions options;
        options.onClosed = [&](const QString &) { ++retired; throw 10; };
        iiMultimodalAgent::mcp::serveStdio(std::move(options), {}, input[0], output[1]);
    });
    constexpr char packet[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n";
    bool ok = ::write(input[1], packet, sizeof(packet) - 1) == sizeof(packet) - 1;
    pollfd waiting{output[0], POLLIN, 0};
    char reply[4096];
    ok = ok && ::poll(&waiting, 1, 5000) > 0 && ::read(output[0], reply, sizeof(reply)) > 0;
#if defined(__APPLE__) && defined(F_GETNOSIGPIPE)
    // Readiness is only a snapshot. A different thread can release the
    // endpoint between poll and write, so protection must already be live.
    const int liveProtection = ::fcntl(output[1], F_GETNOSIGPIPE);
    if (liveProtection != 1) std::cerr << "missing live pipe protection " << liveProtection << '\n';
    ok = ok && liveProtection == 1;
#endif
    ::close(output[0]);
    const bool disconnected = worker.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    ::close(input[1]);
    try { worker.get(); }
    catch (const std::exception &error) { std::cerr << error.what() << '\n'; ok = false; }
    catch (...) { std::cerr << "unexpected stdio worker exception\n"; ok = false; }
    ok = ok && disconnected && retired == 1 && ::fcntl(input[0], F_GETFL) == inFlags
        && ::fcntl(output[1], F_GETFL) == outFlags;
#if defined(__APPLE__) && defined(F_GETNOSIGPIPE)
    ok = ok && ::fcntl(output[1], F_GETNOSIGPIPE) == int(alreadyProtected);
#endif
    if (!ok) std::cerr << "initial protection " << alreadyProtected << ", poll " << waiting.revents
        << ", disconnected " << disconnected << ", retired " << retired
        << ", flags " << inFlags << "->" << ::fcntl(input[0], F_GETFL)
        << ", " << outFlags << "->" << ::fcntl(output[1], F_GETFL) << '\n';
    ::close(input[0]);
    ::close(output[1]);
    return ok;
}
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (exercisePipe(false) && exercisePipe(true)) return 0;
    std::cerr << "MCP output disconnection or descriptor ownership failed\n";
    return 1;
}
