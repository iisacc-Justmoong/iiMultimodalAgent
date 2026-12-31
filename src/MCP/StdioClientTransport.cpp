#include <AgentProcess.h>
#include <string>
#include <vector>
#include <cstdint>
#include <iiMultimodalAgent/mcp/ClientTransport.h>
#include <iiMultimodalAgent/mcp/Protocol.h>
#include <chrono>
#include <thread>
#if defined(__unix__) || defined(__APPLE__)
#include <signal.h>
#endif

namespace iiMultimodalAgent::mcp::detail {
namespace {
class StdioTransport final : public ClientTransport {
    StdioOptions options;
    std::optional<ii::process::Process> process;
    std::string input, stderrBytes;
    std::string pending;
public:
    explicit StdioTransport(StdioOptions o) : options(std::move(o)) {
        require(!options.program.empty() && !options.program.contains('\0')
            && options.maxStderrBytes >= 0, "Invalid MCP process", ErrorCode::InvalidArgument);
        for (const auto& arg : options.arguments)
            require(!arg.contains('\0'), "NUL in MCP process argument", ErrorCode::InvalidArgument);
    }
    void start() override {
        process.emplace(child::launch(options.program,options.arguments,options.workingDirectory,&options.environment));
    }
    void send(const std::string& frame) override {
        require(pending.size()+frame.size()<=options.maxQueuedBytes,"MCP subprocess stopped consuming its input",ErrorCode::ResourceLimit);
        pending+=frame; child::flush(*process,pending);
    }
    std::vector<TransportEvent> poll() override {
        std::vector<TransportEvent> result; std::size_t bytes=0;
        child::flush(*process,pending);
        child::tail(*process,stderrBytes,options.maxStderrBytes);
        const auto status=child::exit(*process);
        for (;;) {
            auto block=child::receive(process->output());
            if(block.empty())break;
            input+=block; std::size_t newline;
            while((newline=input.find('\n'))!=std::string::npos) {
                require(newline <= options.maxMessageBytes, "MCP frame exceeds limit", ErrorCode::ResourceLimit);
                bytes += newline+1;
                require(bytes <= options.maxQueuedBytes, "MCP input exceeds queue limit", ErrorCode::ResourceLimit);
                result.push_back({input.substr(0,newline), {}, {}, false}); input.erase(0, newline + 1);
            }
            require(input.size() <= options.maxMessageBytes, "MCP frame exceeds limit", ErrorCode::ResourceLimit);
        }
        if(!status&&result.empty())std::this_thread::sleep_for(std::chrono::milliseconds(4));
        if(status) {
            const auto error = std::make_exception_ptr(Error(input.empty() ? ErrorCode::RuntimeFailure : ErrorCode::ProtocolError,
                input.empty() ? "MCP server exited (code " + std::to_string(status->code) + ")" : "MCP server exited with an unterminated frame"));
            result.push_back({{}, {}, error, false});
        }
        return result;
    }
    std::string diagnostics() const override { return stderrBytes; }
    void close() override {
        if (!process) return;
        (void)process->input().close();
        auto wait=std::chrono::milliseconds(options.shutdownTimeoutMs);
        auto result=process->wait_for(wait);
        if(!result||!*result)child::stop(*process,wait);
        child::tail(*process,stderrBytes,options.maxStderrBytes);
        process.reset();pending.clear();input.clear();
    }
};
}
std::unique_ptr<ClientTransport> stdioTransport(StdioOptions options) { return std::make_unique<StdioTransport>(std::move(options)); }
}
