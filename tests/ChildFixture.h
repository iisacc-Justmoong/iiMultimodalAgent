#pragma once
#include "NativeFixture.h"
#include <AgentProcess.h>
#include <iiSDKCore/Core/Text/Encoding.h>

namespace agent_ctest {
using iiMultimodalAgent::child::launch;
using Process=ii::process::Process;
/// Capture on the calling thread. Preserve a clear distinction between a
/// deadline, abnormal termination and a normal nonzero status from a fixture.
struct Report final {
    int code=-1;
    std::string output,diagnostic;
};
inline Report collect(Process& worker,int milliseconds) {
    ii::process::CommunicationOptions options;
    options.deadline=ii::core::Deadline::after(std::chrono::milliseconds(milliseconds));
    options.polling_interval=std::chrono::milliseconds(5);
    auto report=worker.communicate({},options);
    if(!report)throw std::runtime_error("Fixture communication: "+report.error().message);
    if(report->output_truncated||report->error_truncated)throw std::runtime_error("Fixture output truncated");
    if(report->exit.reason==ii::process::ExitReason::timed_out)throw std::runtime_error("Fixture timed out");
    auto bytes=[](const auto& buffer){
        return buffer.empty()?std::string{}:std::string(reinterpret_cast<const char*>(buffer.data()),buffer.size());
    };
    return {report->exit.reason==ii::process::ExitReason::exited?int(report->exit.code):-1,
        bytes(report->output),bytes(report->error)};
}
inline Report run(const std::string& program,const std::vector<std::string>& args,const std::string& root={},int milliseconds=30000) {
    auto process=launch(program,args,root,nullptr);
    return collect(process,milliseconds);
}
inline std::string findProgram(std::string name) {
#ifdef _WIN32
    constexpr char separator=';';
    if(!name.ends_with(".exe"))name+=".exe";
#else
    constexpr char separator=':';
#endif
    for(const auto& dir:ii::core::split_fields(environment("PATH"),separator,true)){
        const auto candidate=iiFileProvider::fsio::PathInfo(dir).join(name);
        if(iiFileProvider::fsio::PathInfo(candidate).regular())return candidate;
    }
    return {};
}
/// Interactive peers own line buffering. No read may discard a second frame
/// delivered in the same pipe transfer, and stderr cannot block the child.
struct Conversation final {
    Process process;
    std::string input,diagnostic;
    explicit Conversation(Process value):process(std::move(value)){}
    std::string line(int timeout) {
        using namespace std::chrono;
        const auto deadline=steady_clock::now()+milliseconds(timeout);
        for(;;){
            auto end=input.find('\n');
            if(end!=std::string::npos){
                auto row=input.substr(0,end);input.erase(0,end+1);return row;
            }
            if(input.size()>8*1024*1024||steady_clock::now()>=deadline)throw std::runtime_error("Fixture line missing: "+diagnostic);
            iiMultimodalAgent::child::tail(process,diagnostic,65536);
            auto bytes=iiMultimodalAgent::child::receive(process.output());
            if(bytes.empty()){
                if(iiMultimodalAgent::child::exit(process))throw std::runtime_error("Fixture stopped: "+diagnostic);
                std::this_thread::sleep_for(milliseconds(5));
            }
            input+=bytes;
        }
    }
    void send(std::string bytes){
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while(!bytes.empty()){
            iiMultimodalAgent::child::flush(process,bytes);
            if(std::chrono::steady_clock::now()>=deadline)throw std::runtime_error("Fixture send timed out");
            if(!bytes.empty())std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
};
}
