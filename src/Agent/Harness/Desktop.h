#pragma once
#include <iiMultimodalAgent/Export.h>
#include <cstdint>
#include <expected>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

namespace ii::harness {
/// Stable failure categories. Platform errors never trigger a screen capture or another target.
enum class Fault { unavailable, denied, changed, failed, cancelled };
template <class T> using Reading = std::expected<T, Fault>;

/// Obtained by a trusted host from probe. Birth is an opaque OS creation stamp, not wall time.
struct Target final {
    std::uint32_t pid{};
    std::uint64_t birth{};
    std::string name;
    bool operator==(const Target&) const = default;
};
/// A single OS process, independent of accessibility permission and visible windows.
struct Process final {
    Target target;
    std::uint32_t threads{};
};
/// A host-private identity, a readable description and at most one supported action.
/// Empty verb means read-only. Never put field contents, credentials or pointers in labels.
struct Control final {
    std::string key, role, label, verb;
    bool operator==(const Control&) const = default;
};
/// Host-supplied process and semantic surfaces. No implicit desktop access.
/// Check the token between provider calls. perform must revalidate the process, exact control
/// and cancellation again at its native action boundary. OS calls already begun may finish.
struct Desktop final {
    std::function<Reading<Process>(std::uint32_t)> probe;
    std::function<Reading<std::vector<Control>>(const Target&, std::stop_token)> controls;
    std::function<Reading<void>(const Target&, const Control&, std::stop_token)> perform;
};
/// Build the platform adapter without prompting or enumerating applications. The host supplies the PID.
[[nodiscard]] IIMULTIMODALAGENT_EXPORT Desktop native_desktop();
} // namespace ii::harness
