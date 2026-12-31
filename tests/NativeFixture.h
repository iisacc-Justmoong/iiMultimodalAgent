#pragma once
#include <iiFileProviderNativeDirectory.h>
#include <AgentFiles.h>
#include <RequestId.h>
#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <filesystem>
#include <thread>
#include <vector>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace agent_ctest {
/// Use the same UUID generation as the service without delimiter characters.
inline std::string uniqueSuffix(){
    auto id=iiLocalLLM::detail::requestId();
    std::erase(id,'-');
    return id;
}
/// Test fixtures are generated in the CTest work directory, never under the
/// installed SDK. Each test owns an exclusive tree and cannot adopt a peer's.
class Workspace final {
    iiFileProvider::native::TemporaryDirectory storage_;
public:
    explicit Workspace(std::filesystem::path directory=std::filesystem::temp_directory_path()):storage_(directory) {
        if(!storage_.isValid())throw std::runtime_error("Cannot reserve test directory");
    }
    bool isValid() const{return storage_.isValid();}
    std::string path() const{return iiFileProvider::fsio::text(storage_.path());}
    std::string join(std::string_view child) const{return iiFileProvider::fsio::PathInfo(path()).join(child);}
};
/// Synthetic samples stay byte-exact, including multibyte UTF-8.
inline std::string repeat(std::string_view sample,int count){
    std::string result;
    while(count-->0)result+=sample;
    return result;
}
template<class T> T consume(std::vector<T>& values){
    auto head=std::move(values.at(0));values.erase(values.begin());return head;
}
/// Destructive fixture operations are limited to explicit paths owned by
/// the calling test. Enforce exclusive destinations during directory swaps.
inline bool moveFolder(std::string_view from,std::string_view to) {
    return iiFileProvider::native::publishDirectoryExclusive(iiFileProvider::fsio::path(from),iiFileProvider::fsio::path(to)).succeeded;
}
inline bool removeEmpty(std::string_view name){
    iiFileProvider::fsio::PathInfo info(name);
    if(info.linked()||!info.directory())return false;
    std::error_code error;
    return std::filesystem::remove(info.nativePath(),error)&&!error;
}
inline std::size_t occurrences(std::string_view text,std::string_view pattern) {
    std::size_t count=0;
    if(!pattern.empty())for(auto where=text.find(pattern);where!=std::string_view::npos;where=text.find(pattern,where+pattern.size()))++count;
    return count;
}
inline std::string environment(const char* name) {
    const auto* value=std::getenv(name);return value?value:"";
}
inline bool openAppend(iiFileProvider::native::Device& device,const std::filesystem::path& path) {
    try{device.open(path,{.write=true,.append=true,.noFollow=true});return device.isOpen();}
    catch(const iiFileProvider::native::FileError&){return false;}
}
inline bool exists(std::string_view path){return iiFileProvider::fsio::PathInfo(path).exists();}
inline bool remove(std::string_view path){return iiFileProvider::fsio::removeFile(path);}
inline bool rename(std::string_view from,std::string_view to) {
    return iiFileProvider::native::renameFileExclusive(iiFileProvider::fsio::path(from),iiFileProvider::fsio::path(to)).succeeded;
}
inline bool copy(std::string_view from,std::string_view to) {
    try{return iiFileProvider::fsio::copyFile(iiFileProvider::fsio::path(from),iiFileProvider::fsio::path(to));}
    catch(...){return false;}
}
inline bool link(std::string_view from,std::string_view to) {
    std::error_code ec;
    std::filesystem::create_symlink(iiFileProvider::fsio::path(from),iiFileProvider::fsio::path(to),ec);
    return !ec;
}
/// Locate the helper executable without relying on the process PATH.
inline std::string executable(){
    std::filesystem::path result;
#if defined(__APPLE__)
    std::uint32_t size=0;
    _NSGetExecutablePath(nullptr,&size);
    std::vector<char> bytes(size);
    if(_NSGetExecutablePath(bytes.data(),&size)==0)result=bytes.data();
#elif defined(_WIN32)
    std::vector<wchar_t> bytes(32768);
    auto n=GetModuleFileNameW(nullptr,bytes.data(),static_cast<DWORD>(bytes.size()));
    if(n>0&&n<bytes.size())result=bytes.data();
#elif defined(__linux__)
    result=std::filesystem::read_symlink("/proc/self/exe");
#endif
    if(result.empty())throw std::runtime_error("Test executable path unavailable");
    return iiFileProvider::fsio::text(std::filesystem::canonical(result));
}
}
