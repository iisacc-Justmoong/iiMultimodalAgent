#pragma once
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>

#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <cstdint>

#include <AgentFiles.h>

#include <iiMultimodalAgent/Inference.h>
#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
namespace iiMultimodalAgent::agent::detail {
// Callers resolve canonical paths and enforce their own discovery roots first.
inline std::string readContextFile(const std::string& root, const std::string& path, int maxBytes, const CancellationToken& token) {
    token.throwIfCancelled();
    const auto relative = iiFileProvider::fsio::PathInfo(root).relative(path);
    if (relative == ".." || relative.starts_with("../") || iiFileProvider::fsio::path(relative).is_absolute())
        throw Error(ErrorCode::InvalidArgument, "Context file escapes its root");
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);
#if defined(__unix__) || defined(__APPLE__)
    int fd = ::open(std::string(root).data(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) throw Error(ErrorCode::StorageFailure, "Cannot open context root");
    const auto parts = ii::core::split_fields(relative, '/');
    for (std::ptrdiff_t i = 0; i < parts.size(); ++i) {
        const int next = ::openat(fd, std::string(parts[i]).data(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW
            | (i + 1 < parts.size() ? O_DIRECTORY : O_NONBLOCK));
        ::close(fd); fd = next;
        if (fd < 0) throw Error(ErrorCode::StorageFailure, "Cannot safely open context file");
    }
    struct stat status{};
    if (::fstat(fd, &status) || !S_ISREG(status.st_mode)) { ::close(fd); throw Error(ErrorCode::StorageFailure, "Context is not a regular file"); }
    try { file.attach(fd,true,{.read=true}); } catch(...) { ::close(fd); throw Error(ErrorCode::StorageFailure, "Cannot read context file"); }
#else
    if (!iiFileProvider::fsio::PathInfo(path).regular() || !agent_files::openRead(file,filePathForIO)) throw Error(ErrorCode::StorageFailure, "Cannot read context file");
#endif
    const auto bytes = agent_files::read(file,std::int64_t(maxBytes) + 1);
    token.throwIfCancelled();
    if (file.failed()) throw Error(ErrorCode::StorageFailure, "Cannot read context file");
    if (bytes.size() > maxBytes || file.pos()!=file.size()) throw Error(ErrorCode::ResourceLimit, "Context file exceeds byte limit");
    return bytes;
}
}
