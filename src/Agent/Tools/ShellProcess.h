#pragma once
#include <AgentProcess.h>
#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent::detail {
struct ShellExit { int code; bool crashed; };
/// The worker owns the entire subprocess lifetime. Both shell calls and
/// structured invocations share cancellation, input EOF and final draining.
inline ShellExit shellProcess(const std::string& workspace, const std::string& command, int timeoutMs,
    const CancellationToken& token, const std::function<void()>& started,
    const std::function<void(const std::string&, bool)>& output,
    const std::string& input = {}, const ii::process::Environment* environment = nullptr,
    const std::string& program = {}, const std::vector<std::string>& arguments = {}, const std::function<void()>& inputClosed = {}) {

    token.throwIfCancelled();
#if defined(_WIN32)
    const std::string shell="bash";
#else
    const std::string shell="/bin/bash";
#endif
    auto process=child::launch(program.empty()?shell:program,
        program.empty()?std::vector<std::string>{"--noprofile","--norc","-c",command}:arguments,workspace,environment);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeoutMs);
    auto drain=[&]{
        bool received=false;
        for(bool error:{false,true}){
            auto bytes=child::receive(error?process.error():process.output());
            if(!bytes.empty()){received=true;output(bytes,error);}
        }
        return received;
    };
    try {
        if(started)started();
        std::string_view pending=input;
        bool closed=false;
        for(;;) {
            token.throwIfCancelled();
            if(std::chrono::steady_clock::now()>=deadline)throw Error(ErrorCode::Timeout,"Shell command timed out");
            auto sent=child::send(process,pending);pending.remove_prefix(sent);
            if(!closed&&pending.empty()){
                (void)process.input().close();closed=true;token.throwIfCancelled();if(inputClosed)inputClosed();
            }
            const bool received=drain();
            if(const auto status=child::exit(process)) {
                while(drain()){}
                const auto code=status->code;
                bool crashed=status->reason!=ii::process::ExitReason::exited;
#ifdef _WIN32
                crashed=crashed||(program.empty()&&code>=256&&code<=0x7f00&&(code&0xff)==0)||code>=0x80000000;
#endif
                return {static_cast<int>(code),crashed};
            }
            if(!received&&!sent)std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    } catch(...) {
        auto failure=std::current_exception();
        child::stop(process);
        try {while(drain()){} } catch(...) {}
        std::rethrow_exception(failure);
    }
}
}
