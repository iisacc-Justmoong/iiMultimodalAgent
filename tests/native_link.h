#pragma once



#include "NativeFixture.h"



#include <PathInfo.h>

#include <FileOperations.h>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif
inline bool createNativeTestLink(const std::string &target, const std::string &link) {
#ifdef _WIN32
    const DWORD type = iiFileProvider::fsio::PathInfo(target).directory() ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
    return CreateSymbolicLinkW(reinterpret_cast<LPCWSTR>(link.utf16()),
        reinterpret_cast<LPCWSTR>(target.utf16()), type | 2) != 0;
#else
    return agent_ctest::link(target, link);
#endif
}

inline bool removeNativeTestLink(const std::string &link) {
#ifdef _WIN32
    return iiFileProvider::fsio::PathInfo(link).directory() ? RemoveDirectoryW(reinterpret_cast<LPCWSTR>(link.utf16())) != 0
        : DeleteFileW(reinterpret_cast<LPCWSTR>(link.utf16())) != 0;
#else
    return agent_ctest::remove(link);
#endif
}
