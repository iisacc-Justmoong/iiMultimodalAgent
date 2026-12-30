#include "Native.h"
#include <ApplicationServices/ApplicationServices.h>
#include <libproc.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>

namespace ii::harness::native {
// proc_pidinfo returns a single coherent creation stamp, executable name and thread count.
Reading<Process> probe(std::uint32_t pid) {
    if (!pid || pid > INT_MAX)
        return std::unexpected(Fault::unavailable);
    proc_taskallinfo info{};
    if (proc_pidinfo(static_cast<int>(pid), PROC_PIDTASKALLINFO, 0, &info, sizeof(info)) != sizeof(info))
        return std::unexpected(errno == EPERM || errno == EACCES ? Fault::denied : Fault::unavailable);
    const auto& b = info.pbsd;
    if (b.pbi_pid != pid || !info.ptinfo.pti_threadnum)
        return std::unexpected(Fault::changed);
    auto name = b.pbi_name[0] ? std::string(b.pbi_name, strnlen(b.pbi_name, sizeof b.pbi_name))
                              : std::string(b.pbi_comm, strnlen(b.pbi_comm, sizeof b.pbi_comm));
    return Process{{pid, b.pbi_start_tvsec * 1000000 + b.pbi_start_tvusec, std::move(name)},
                   static_cast<std::uint32_t>(info.ptinfo.pti_threadnum)};
}

namespace {
// Own every Copy/Create result only until the current scan completes.
struct Release final {
    void operator()(CFTypeRef ref) const noexcept {
        CFRelease(ref);
    }
};
template <class T> using Ref = std::unique_ptr<std::remove_pointer_t<T>, Release>;

// Only request public roles, identifiers and the titles of known non-editable controls.
std::string attribute(AXUIElementRef item, CFStringRef name) {
    CFTypeRef raw = nullptr;
    if (AXUIElementCopyAttributeValue(item, name, &raw) != kAXErrorSuccess || !raw)
        return {};
    Ref<CFTypeRef> value(raw);
    if (CFGetTypeID(raw) != CFStringGetTypeID())
        return {};
    auto text = static_cast<CFStringRef>(raw);
    char buffer[1025];
    CFIndex bytes = 0;
    const auto length = CFStringGetLength(text);
    if (length > 1024 || CFStringGetBytes(text, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false,
                                          reinterpret_cast<UInt8*>(buffer), 1024, &bytes) != length)
        return {};
    return {buffer, static_cast<std::size_t>(bytes)};
}

// Check element identity alongside PID and creation time. Never request AXValue or selected text.
bool owned(AXUIElementRef item, const Target& app) {
    pid_t pid = 0;
    return AXUIElementGetPid(item, &pid) == kAXErrorSuccess && pid == static_cast<pid_t>(app.pid);
}

struct Entry final {
    Ref<AXUIElementRef> element;
    std::string path;
};

// Bound provider work even when children form cycles or the target exports a very large tree.
void children(std::vector<Entry>& queue, AXUIElementRef item, const std::string& path, CFStringRef kind) {
    if (queue.size() >= 256)
        return;
    CFArrayRef raw = nullptr;
    if (AXUIElementCopyAttributeValues(item, kind, 0, static_cast<CFIndex>(256 - queue.size()), &raw) !=
            kAXErrorSuccess ||
        !raw)
        return;
    Ref<CFArrayRef> values(raw);
    for (CFIndex i = 0; i < CFArrayGetCount(raw) && queue.size() < 256; ++i) {
        auto value = CFArrayGetValueAtIndex(raw, i);
        if (!value || CFGetTypeID(value) != AXUIElementGetTypeID())
            continue;
        queue.push_back({Ref<AXUIElementRef>(static_cast<AXUIElementRef>(CFRetain(value))),
                         path + "/" + std::to_string(i)});
    }
}
} // namespace

// A fresh AX tree is resolved on every call. Missing OS permission is reported without prompting.
Reading<std::vector<Control>> scan(const Target& app, const Control* selection, std::stop_token stop) {
    if (stop.stop_requested())
        return std::unexpected(Fault::cancelled);
    auto current = probe(app.pid);
    if (!current || current->target != app)
        return std::unexpected(Fault::changed);
    if (!AXIsProcessTrusted())
        return std::unexpected(Fault::denied);
    Ref<AXUIElementRef> root(AXUIElementCreateApplication(static_cast<pid_t>(app.pid)));
    if (!root)
        return std::unexpected(Fault::unavailable);
    AXUIElementSetMessagingTimeout(root.get(), 0.25f);
    std::vector<Entry> queue;
    queue.reserve(256);
    children(queue, root.get(), "w", kAXWindowsAttribute);
    std::vector<Control> controls;
    for (std::size_t i = 0; i < queue.size(); ++i) {
        if (stop.stop_requested())
            return std::unexpected(Fault::cancelled);
        auto element = queue[i].element.get();
        if (!owned(element, app))
            continue;
        AXUIElementSetMessagingTimeout(element, 0.25f);
        auto role = attribute(element, kAXRoleAttribute);
        if (role.empty() || role == "AXTextField" || role == "AXTextArea" || role == "AXSecureTextField")
            continue;
        if (role == "AXWindow" || role == "AXButton" || role == "AXCheckBox" || role == "AXRadioButton" ||
            role == "AXLink") {
            auto label = attribute(element, kAXTitleAttribute);
            if (label.empty())
                label = attribute(element, kAXDescriptionAttribute);
            auto key = queue[i].path + ":" + std::to_string(CFHash(element)) + ":" +
                       attribute(element, kAXIdentifierAttribute);
            Control control{std::move(key), role, label,
                            label.empty()        ? ""
                            : role == "AXWindow" ? "raise"
                                                 : "press"};
            if (selection && control == *selection && !control.verb.empty()) {
                auto fresh = probe(app.pid);
                if (!fresh || fresh->target != app || !owned(element, app))
                    return std::unexpected(Fault::changed);
                if (stop.stop_requested())
                    return std::unexpected(Fault::cancelled);
                auto status = AXUIElementPerformAction(element, control.verb == "raise" ? kAXRaiseAction
                                                                                        : kAXPressAction);
                if (status != kAXErrorSuccess)
                    return std::unexpected(Fault::failed);
                return controls;
            }
            controls.push_back(std::move(control));
        }
        children(queue, element, queue[i].path, kAXChildrenAttribute);
    }
    if (selection)
        return std::unexpected(Fault::changed);
    return controls;
}
} // namespace ii::harness::native
