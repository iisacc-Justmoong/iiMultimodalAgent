#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <iiJson/Document.h>
#include <string>
#include <iiMultimodalAgent/mcp/Server.h>
#include <iiMultimodalAgent/mcp/Protocol.h>
#include <cerrno>
#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#endif

namespace iiMultimodalAgent::mcp {
#if defined(__unix__) || defined(__APPLE__)
namespace {
class NonblockingFd {
public:
    explicit NonblockingFd(int fd) : fd_(fd), flags_(::fcntl(fd, F_GETFL)) {
        detail::require(flags_ >= 0 && ::fcntl(fd_, F_SETFL, flags_ | O_NONBLOCK) == 0,
            "Cannot configure MCP stdio descriptor", ErrorCode::RuntimeUnavailable);
    }
    ~NonblockingFd() { ::fcntl(fd_, F_SETFL, flags_); }
private:
    int fd_, flags_;
};
#if defined(__APPLE__) && defined(F_SETNOSIGPIPE) && defined(F_GETNOSIGPIPE)
// Darwin may deliver a pipe signal to a different thread. Protect the
// exclusive output descriptor for the session and restore the owner's flag
// even when protocol setup or frame processing fails.
class PipeWriteProtection {
public:
    explicit PipeWriteProtection(int fd) : fd_(fd), previous_(::fcntl(fd, F_GETNOSIGPIPE)) {
        detail::require(previous_ >= 0 && (previous_ || ::fcntl(fd, F_SETNOSIGPIPE, 1) == 0),
            "Cannot protect MCP output from SIGPIPE", ErrorCode::RuntimeFailure);
    }
    PipeWriteProtection(const PipeWriteProtection &) = delete;
    PipeWriteProtection &operator=(const PipeWriteProtection &) = delete;
    ~PipeWriteProtection() {
        if (!previous_) ::fcntl(fd_, F_SETNOSIGPIPE, 0);
    }
private:
    const int fd_, previous_;
};
#else
// Block only for the calling thread's write. A pre-existing pending signal
// belongs to the caller, even when that thread already blocked SIGPIPE.
class PipeSignalMask {
public:
    PipeSignalMask() {
        sigemptyset(&set_); sigaddset(&set_, SIGPIPE);
        detail::require(::pthread_sigmask(SIG_BLOCK, &set_, &before_) == 0,
            "Cannot block stdio SIGPIPE", ErrorCode::RuntimeFailure);
        sigset_t pending{};
        if (::sigpending(&pending) != 0) {
            ::pthread_sigmask(SIG_SETMASK, &before_, nullptr);
            throw Error(ErrorCode::RuntimeFailure, "Cannot check pending stdio signals");
        }
        hadPending_ = sigismember(&pending, SIGPIPE) == 1;
    }
    PipeSignalMask(const PipeSignalMask &) = delete;
    PipeSignalMask &operator=(const PipeSignalMask &) = delete;
    ~PipeSignalMask() { ::pthread_sigmask(SIG_SETMASK, &before_, nullptr); }

    // EPIPE is the only write result that can generate this signal. Ignore
    // dispositions do not queue it, so never perform an unconditional wait.
    void consumeBrokenPipe() const noexcept {
        if (hadPending_) return;
        sigset_t pending{};
        if (::sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
            int signal = 0;
            while (::sigwait(&set_, &signal) == EINTR) {}
        }
    }
private:
    sigset_t set_{}, before_{};
    bool hadPending_ = false;
};
#endif
}
#endif
void serveStdio(ServerOptions options, CancellationToken cancellation, int inputFd, int outputFd) {
#if defined(__unix__) || defined(__APPLE__)
    detail::require(inputFd >= 0 && outputFd >= 0 && inputFd != outputFd, "Invalid MCP stdio descriptors", ErrorCode::InvalidArgument);
    const int maxFrame = options.maxMessageBytes, maxQueued = options.maxQueuedBytes;
#if defined(__APPLE__) && defined(F_SETNOSIGPIPE) && defined(F_GETNOSIGPIPE)
    PipeWriteProtection pipeProtection(outputFd);
#endif
    NonblockingFd input(inputFd), output(outputFd);
    ServerSession session(std::move(options)); std::string incoming, outgoing; std::ptrdiff_t written = 0;
    while (!cancellation.isCancelled()) {
        if (outgoing.empty()) {
            for (const auto& message : session.takeMessages()) outgoing += detail::encodeValue(message, maxFrame);
            written = 0;
        }
        if (session.isClosed()) { session.takeMessages(); break; }
        if (outgoing.empty()) {
            // Darwin does not report a closed pipe reader when events is zero.
            // Probe separately so an idle writable pipe cannot spin the main poll.
            pollfd outputState{outputFd, POLLOUT, 0};
            const int ready = ::poll(&outputState, 1, 0);
            if (ready < 0 && errno == EINTR) continue;
            detail::require(ready >= 0, "MCP stdout health check failed", ErrorCode::RuntimeFailure);
            if (outputState.revents & (POLLERR | POLLHUP)) break;
            detail::require(!(outputState.revents & POLLNVAL), "MCP output descriptor failed", ErrorCode::RuntimeFailure);
        }
        pollfd descriptors[]{{inputFd, POLLIN, 0}, {outputFd, short(outgoing.empty() ? 0 : POLLOUT), 0}};
        const int ready = ::poll(descriptors, 2, 10);
        if (ready < 0 && errno == EINTR) continue;
        detail::require(ready >= 0, "MCP stdio poll failed", ErrorCode::RuntimeFailure);
        if (descriptors[0].revents & (POLLIN | POLLHUP)) {
            char buffer[65536]; const auto count = ::read(inputFd, buffer, sizeof(buffer));
            if (count == 0) {
                detail::require(incoming.empty(), "MCP stdin ended inside a frame", ErrorCode::ProtocolError); break;
            }
            if (count < 0) detail::require(errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR, "MCP stdin read failed", ErrorCode::RuntimeFailure);
            else incoming.append(buffer, count);
            std::size_t newline;
            while ((newline = incoming.find('\n')) != std::string::npos) {
                detail::require(newline <= maxFrame, "MCP input frame exceeds limit", ErrorCode::ResourceLimit);
                const auto frame = incoming.substr(0,newline); incoming.erase(0, newline + 1);
                const std::string utf8 = frame;const bool decoderInvalid=!ii::core::valid_utf8(utf8); (void)(utf8);
                const auto document = ii::json::read_document(frame).value_or(ii::json::Item{});
                if (decoderInvalid || document.missing()) {
                    outgoing += detail::encode(detail::rpcError(nullptr, -32700, "Invalid UTF-8 JSON frame"), maxFrame);
                } else if (document.is_array()) session.receiveBatch(document.array());
                else if (!document.is_object()) {
                    outgoing += detail::encode(detail::rpcError(nullptr, -32600, "MCP expects a JSON-RPC object"), maxFrame);
                } else session.receive(document.object());
                detail::require(outgoing.size() <= maxQueued, "MCP stdio output exceeds limit", ErrorCode::ResourceLimit);
            }
            detail::require(incoming.size() <= maxFrame, "MCP input frame exceeds limit", ErrorCode::ResourceLimit);
        }
        detail::require(!(descriptors[0].revents & (POLLERR | POLLNVAL)), "MCP input descriptor failed", ErrorCode::RuntimeFailure);
        if (descriptors[1].revents & (POLLERR | POLLHUP)) break;
        detail::require(!(descriptors[1].revents & POLLNVAL), "MCP output descriptor failed", ErrorCode::RuntimeFailure);
        if (!outgoing.empty() && (descriptors[1].revents & POLLOUT)) {
            ssize_t count; int writeError = 0;
            {
#if !(defined(__APPLE__) && defined(F_SETNOSIGPIPE) && defined(F_GETNOSIGPIPE))
                PipeSignalMask pipeSignals;
#endif
                count = ::write(outputFd, outgoing.data() + written, size_t(outgoing.size() - written));
                if (count < 0) writeError = errno;
#if !(defined(__APPLE__) && defined(F_SETNOSIGPIPE) && defined(F_GETNOSIGPIPE))
                if (writeError == EPIPE) pipeSignals.consumeBrokenPipe();
#endif
            }
            if (count < 0 && writeError == EPIPE) break;
            if (count < 0) detail::require(writeError == EAGAIN || writeError == EWOULDBLOCK || writeError == EINTR, "MCP stdout write failed", ErrorCode::RuntimeFailure);
            else written += count;
            if (written == outgoing.size()) { outgoing.clear(); written = 0; }
        }
    }
    session.close();
#else
    (void)(options); (void)(cancellation); (void)(inputFd); (void)(outputFd);
    throw Error(ErrorCode::RuntimeUnavailable, "This platform requires a ServerSession transport adapter; POSIX stdio is unavailable");
#endif
}
}
