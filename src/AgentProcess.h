#pragma once
#include <iiSDKCore/Process/Process.h>
#include <iiMultimodalAgent/Inference.h>
#include <FileOperations.h>
#include <algorithm>
#include <array>
#include <thread>
#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#include <signal.h>
#elif defined(_WIN32)
#include <process.h>
#endif

namespace iiMultimodalAgent::child {
using namespace std::chrono_literals;
using Process=ii::process::Process;
/// Explicit argument vector and optional, complete environment. The caller
/// exclusively owns the returned process, its tree and its three pipe ends.
inline Process launch(const std::string& program,const std::vector<std::string>& args,
        const std::string& directory,const ii::process::Environment* env) {
    ii::process::Launch options;
    options.arguments.push_back(program);
    options.arguments.append_range(args);
    if(!directory.empty())options.working_directory=iiFileProvider::fsio::path(directory);
    options.inherit_environment=!env;
    if(env)for(const auto& [key,value]:*env)options.environment.emplace(key,value);
    auto result=Process::start(options);
    if(!result)throw Error(ErrorCode::RuntimeUnavailable,"Could not start process: "+result.error().message);
    return std::move(*result);
}
/// A single nonblocking transfer keeps both streams, cancellation and input
/// responsive when a peer fills one pipe before consuming its own input.
inline std::string receive(ii::io::Channel pipe) {
    std::array<std::byte,65536> buffer;
    const auto data=pipe.read(buffer);
    if(!data) {
        if(data.error().code==ii::io::ErrorCode::would_block||data.error().code==ii::io::ErrorCode::closed)return {};
        throw Error(ErrorCode::RuntimeFailure,"Process pipe read failed");
    }
    return std::string(reinterpret_cast<const char*>(buffer.data()),data->bytes);
}
inline std::size_t send(Process& process,std::string_view input) {
    if(input.empty())return 0;
    auto result=process.input().write(std::as_bytes(std::span(input.substr(0,65536))));
    if(result)return *result;
    if(result.error().code==ii::io::ErrorCode::would_block)return 0;
    throw Error(ErrorCode::RuntimeFailure,"Process pipe write failed");
}
inline void flush(Process& process,std::string& bytes) {
    const auto sent=send(process,bytes);
    if(sent)bytes.erase(0,sent);
}
inline void tail(Process& process,std::string& diagnostics,std::size_t limit) {
    diagnostics+=receive(process.error());
    if(diagnostics.size()>limit)diagnostics.erase(0,diagnostics.size()-limit);
}
inline std::optional<ii::process::Exit> exit(Process& process) {
    const auto result=process.poll();
    if(!result)throw Error(ErrorCode::RuntimeFailure,"Process status unavailable");
    return *result;
}
/// A cooperative stop gives the child a short opportunity to write its last
/// diagnostic. The core owner reaps and terminates descendants even on error.
inline void stop(Process& process,std::chrono::milliseconds grace=200ms) noexcept {
    try {
        (void)process.input().close();
#if defined(__unix__) || defined(__APPLE__)
        (void)process.send_signal(SIGTERM,ii::process::SignalTarget::group);
        if(const auto status=process.wait_for(grace);status&&*status)return;
#endif
        (void)process.cancel();
    } catch(...) {}
}
inline std::int64_t parentId() {
#if defined(_WIN32)
    return ::_getpid();
#else
    return ::getpid();
#endif
}
}
