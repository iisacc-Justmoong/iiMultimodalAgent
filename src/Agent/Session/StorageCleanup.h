#pragma once

#include <AgentFiles.h>

#include <PathInfo.h>

#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <filesystem>

#include <iiFileProviderPresentation.h>

namespace iiMultimodalAgent::agent::detail {
// Rollback owns these private directories. Stop derivative publication before
// removing them so an active preview cannot recreate a partially removed tree.
inline bool removeOwnedDirectory(const std::string &path) noexcept {
    try {
        iiFileProvider::native::Presentation::cancelPending(iiFileProvider::fsio::path(path));
        return agent_files::removeOwned(path);
    } catch (...) {
        return false;
    }
}
}
