#pragma once
#include <PathInfo.h>
#include <iiFileProviderNative.h>
#include <iiFileProviderNativeDirectory.h>
#include <stdexcept>

namespace agent_ctest {
/// An independent package consumer needs only exported headers. CTest sets
/// the temporary root, and the fixture releases only its own directory.
class Workspace final {
    iiFileProvider::native::TemporaryDirectory storage_{std::filesystem::temp_directory_path()};
public:
    Workspace() {
        if (!isValid()) throw std::runtime_error("Cannot reserve consumer workspace");
    }
    bool isValid() const { return storage_.isValid(); }
    std::string path() const { return iiFileProvider::fsio::text(storage_.path()); }
    std::string join(std::string_view name) const { return iiFileProvider::fsio::PathInfo(path()).join(name); }
};
inline bool exists(std::string_view name) { return iiFileProvider::fsio::PathInfo(name).exists(); }
}
