#include "Native.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <uiautomation.h>
#include <memory>
#include <set>

namespace ii::harness::native {
namespace {
// COM is scoped to this call. The host must dispatch on a non-UI MTA thread.
struct Apartment final {
    HRESULT status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Apartment() {
        if (SUCCEEDED(status))
            CoUninitialize();
    }
};
struct Release final {
    void operator()(IUnknown* value) const noexcept {
        value->Release();
    }
};
template <class T> using Ref = std::unique_ptr<T, Release>;

// Invalid UTF-16 never acquires an actionable label.
std::string convert(std::wstring_view value) {
    if (value.empty() || value.size() > 32768)
        return {};
    auto count = static_cast<int>(value.size());
    auto length =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), count, nullptr, 0, nullptr, nullptr);
    if (length <= 0 || length > 1024)
        return {};
    std::string text(length, 0);
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), count, text.data(), length, nullptr,
                             nullptr))
        return {};
    return text;
}

// Filter root handles before any UI query. Fixed storage avoids exceptions across Win32 callbacks.
struct Windows final {
    DWORD pid;
    HWND items[64]{};
    unsigned count = 0;
};
BOOL CALLBACK collect(HWND window, LPARAM parameter) {
    auto& list = *reinterpret_cast<Windows*>(parameter);
    DWORD pid = 0;
    if (GetWindowThreadProcessId(window, &pid) && pid == list.pid && IsWindowVisible(window))
        list.items[list.count++] = window;
    return list.count < 64;
}

// Use UIA's opaque runtime identity. Missing IDs never fall back to screen coordinates.
std::string key(IUIAutomationElement* item) {
    SAFEARRAY* raw = nullptr;
    if (FAILED(item->GetRuntimeId(&raw)) || !raw)
        return {};
    std::unique_ptr<SAFEARRAY, decltype(&SafeArrayDestroy)> id(raw, SafeArrayDestroy);
    LONG begin = 0, end = 0;
    if (SafeArrayGetDim(raw) != 1 || SafeArrayGetElemsize(raw) != sizeof(LONG) ||
        FAILED(SafeArrayGetLBound(raw, 1, &begin)) || FAILED(SafeArrayGetUBound(raw, 1, &end)) || begin < 0 ||
        end < begin || end > 128)
        return {};
    std::string name;
    for (auto i = begin; i <= end; ++i) {
        LONG n = 0;
        if (FAILED(SafeArrayGetElement(raw, &i, &n)))
            return {};
        name += "/" + std::to_string(n);
    }
    return name;
}

bool owned(IUIAutomationElement* item, const Target& app) {
    int pid = 0;
    BOOL password = TRUE;
    return SUCCEEDED(item->get_CurrentProcessId(&pid)) && static_cast<DWORD>(pid) == app.pid &&
           SUCCEEDED(item->get_CurrentIsPassword(&password)) && !password;
}
} // namespace

// Open only the specified PID with limited metadata rights. A zero thread count denotes unavailable.
Reading<Process> probe(std::uint32_t pid) {
    if (!pid)
        return std::unexpected(Fault::unavailable);
    std::unique_ptr<void, decltype(&CloseHandle)> handle(
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid), CloseHandle);
    if (!handle)
        return std::unexpected(GetLastError() == ERROR_ACCESS_DENIED ? Fault::denied : Fault::unavailable);
    FILETIME birth{}, exit{}, kernel{}, user{};
    wchar_t path[32768];
    DWORD size = 32768, status = 0;
    if (!GetExitCodeProcess(handle.get(), &status) || status != STILL_ACTIVE ||
        !GetProcessTimes(handle.get(), &birth, &exit, &kernel, &user) ||
        !QueryFullProcessImageNameW(handle.get(), 0, path, &size))
        return std::unexpected(Fault::unavailable);
    std::wstring_view full(path, size);
    auto name = convert(full.substr(full.find_last_of(L"\\/") + 1));
    if (name.empty())
        return std::unexpected(Fault::failed);
    return Process{{pid, (std::uint64_t(birth.dwHighDateTime) << 32) | birth.dwLowDateTime, std::move(name)},
                   0};
}

// Walk only the selected app's control view. Invoke a supported pattern on the same checked element.
Reading<std::vector<Control>> scan(const Target& app, const Control* selection, std::stop_token stop) {
    if (stop.stop_requested())
        return std::unexpected(Fault::cancelled);
    auto process = probe(app.pid);
    if (!process || process->target != app)
        return std::unexpected(Fault::changed);
    Apartment apartment;
    if (FAILED(apartment.status))
        return std::unexpected(Fault::unavailable);
    IUIAutomation* api = nullptr;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation,
                                reinterpret_cast<void**>(&api))) ||
        !api)
        return std::unexpected(Fault::unavailable);
    Ref<IUIAutomation> owner(api);
    IUIAutomationTreeWalker* walker = nullptr;
    if (FAILED(api->get_ControlViewWalker(&walker)) || !walker)
        return std::unexpected(Fault::unavailable);
    Ref<IUIAutomationTreeWalker> tree(walker);
    Windows list{app.pid};
    EnumWindows(collect, reinterpret_cast<LPARAM>(&list));
    std::vector<Ref<IUIAutomationElement>> queue;
    for (unsigned i = 0; i < list.count; ++i) {
        if (stop.stop_requested())
            return std::unexpected(Fault::cancelled);
        IUIAutomationElement* element = nullptr;
        if (SUCCEEDED(api->ElementFromHandle(list.items[i], &element)) && element)
            queue.emplace_back(element);
    }
    std::vector<Control> out;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < queue.size(); ++i) {
        if (stop.stop_requested())
            return std::unexpected(Fault::cancelled);
        auto* item = queue[i].get();
        CONTROLTYPEID type = 0;
        if (!owned(item, app) || FAILED(item->get_CurrentControlType(&type)) || type == UIA_EditControlTypeId)
            continue;
        auto identity = key(item);
        if (!identity.empty() && !seen.insert(identity).second)
            continue;
        if (!identity.empty() && (type == UIA_ButtonControlTypeId || type == UIA_WindowControlTypeId ||
                                  type == UIA_MenuItemControlTypeId || type == UIA_HyperlinkControlTypeId)) {
            BSTR raw = nullptr;
            std::string label;
            if (SUCCEEDED(item->get_CurrentName(&raw)) && raw) {
                std::unique_ptr<OLECHAR, decltype(&SysFreeString)> title(raw, SysFreeString);
                label = convert({raw, SysStringLen(raw)});
            }
            IUIAutomationInvokePattern* action = nullptr;
            BOOL enabled = FALSE;
            if (!label.empty() && SUCCEEDED(item->get_CurrentIsEnabled(&enabled)) && enabled)
                item->GetCurrentPatternAs(UIA_InvokePatternId, IID_IUIAutomationInvokePattern,
                                          reinterpret_cast<void**>(&action));
            Ref<IUIAutomationInvokePattern> invoke(action);
            auto role = type == UIA_WindowControlTypeId     ? "window"
                        : type == UIA_ButtonControlTypeId   ? "button"
                        : type == UIA_MenuItemControlTypeId ? "menu item"
                                                            : "link";
            Control control{identity, role, label, action ? "invoke" : ""};
            if (selection && *selection == control && action) {
                auto fresh = probe(app.pid);
                if (!fresh || fresh->target != app || !owned(item, app) || key(item) != identity)
                    return std::unexpected(Fault::changed);
                if (stop.stop_requested())
                    return std::unexpected(Fault::cancelled);
                if (FAILED(action->Invoke()))
                    return std::unexpected(Fault::failed);
                return out;
            }
            out.push_back(std::move(control));
        }
        IUIAutomationElement* child = nullptr;
        if (queue.size() >= 256 || FAILED(walker->GetFirstChildElement(item, &child)))
            continue;
        while (child) {
            queue.emplace_back(child);
            if (stop.stop_requested())
                return std::unexpected(Fault::cancelled);
            if (queue.size() >= 256)
                break;
            child = nullptr;
            if (FAILED(walker->GetNextSiblingElement(queue.back().get(), &child)))
                break;
        }
    }
    if (selection)
        return std::unexpected(Fault::changed);
    return out;
}
} // namespace ii::harness::native
