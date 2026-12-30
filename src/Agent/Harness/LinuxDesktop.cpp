#include "LinuxDesktop.h"
#include <chrono>
#include <set>

namespace ii::harness::native {
namespace {
// Each scan uses private D-Bus connections. No registry listeners, global hooks or bus activation.
using Bus = std::unique_ptr<GDBusConnection, decltype(&g_object_unref)>;
using atspi::Address;
using atspi::Query;
using atspi::Value;

Bus connect_bus(const char* address) {
    auto flags = static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                   G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION);
    return Bus(address ? g_dbus_connection_new_for_address_sync(address, flags, nullptr, nullptr, nullptr)
                       : nullptr,
               g_object_unref);
}

// GIO takes floating parameters. Each remote call has a deadline and a fixed reply signature.
Value query(GDBusConnection* bus, const Address& node, const char* api, const char* method,
            GVariant* parameters, const char* type) {
    return Value(g_dbus_connection_call_sync(bus, node.owner.c_str(), node.path.c_str(), api, method,
                                             parameters, G_VARIANT_TYPE(type),
                                             G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, nullptr, nullptr),
                 g_variant_unref);
}

// Resolve a unique bus name to an OS pid. Ignore all other providers, including embedded apps.
bool owned(const Query& bus, const Address& node, const Target& target) {
    if (!g_dbus_is_unique_name(node.owner.c_str()))
        return false;
    auto response = bus({"org.freedesktop.DBus", "/org/freedesktop/DBus"}, "org.freedesktop.DBus",
                        "GetConnectionUnixProcessID", g_variant_new("(s)", node.owner.c_str()), "(u)");
    guint pid = 0;
    if (response)
        g_variant_get(response.get(), "(u)", &pid);
    return pid == target.pid;
}

// Only identifiers are read at the registry root. Never request another app's labels or input.
void children(const Query& bus, const Address& parent, std::vector<Address>& queue) {
    if (queue.size() >= 256)
        return;
    auto response = bus(parent, "org.a11y.atspi.Accessible", "GetChildren", nullptr, "(a(so))");
    if (!response)
        return;
    Value items(g_variant_get_child_value(response.get(), 0), g_variant_unref);
    for (gsize i = 0; i < g_variant_n_children(items.get()) && queue.size() < 256; ++i) {
        const char *owner = nullptr, *path = nullptr;
        g_variant_get_child(items.get(), i, "(&s&o)", &owner, &path);
        if (parent.owner == owner || parent.owner == "org.a11y.atspi.Registry")
            queue.push_back({owner, path});
    }
}

std::string name(const Query& bus, const Address& node) {
    auto reply = bus(node, "org.freedesktop.DBus.Properties", "Get",
                     g_variant_new("(ss)", "org.a11y.atspi.Accessible", "Name"), "(v)");
    if (!reply)
        return {};
    GVariant* raw = nullptr;
    g_variant_get(reply.get(), "(v)", &raw);
    Value label(raw, g_variant_unref);
    if (!g_variant_is_of_type(raw, G_VARIANT_TYPE_STRING))
        return {};
    return g_variant_get_string(raw, nullptr);
}

// Whitelist public named controls and explicit press/click actions. No text or value interfaces.
std::pair<std::string, gint> action(const Query& bus, const Address& node) {
    auto result = bus(node, "org.a11y.atspi.Action", "GetActions", nullptr, "(a(sss))");
    if (result) {
        Value items(g_variant_get_child_value(result.get(), 0), g_variant_unref);
        for (gint i = 0; i < 32 && static_cast<gsize>(i) < g_variant_n_children(items.get()); ++i) {
            const char* verb = nullptr;
            g_variant_get_child(items.get(), i, "(&s&s&s)", &verb, nullptr, nullptr);
            if (std::string_view(verb) == "press" || std::string_view(verb) == "click")
                return {verb, i};
        }
    }
    return {"", -1};
}
} // namespace

// AT-SPI works over the accessibility bus, independent of Wayland display pixel access.
Reading<std::vector<Control>> scan(const Target& app, const Control* selection, std::stop_token stop) {
    if (stop.stop_requested())
        return std::unexpected(Fault::cancelled);
    auto current = probe(app.pid);
    if (!current || current->target != app)
        return std::unexpected(Fault::changed);
    auto session = connect_bus(g_getenv("DBUS_SESSION_BUS_ADDRESS"));
    if (!session)
        return std::unexpected(Fault::unavailable);
    auto address =
        query(session.get(), {"org.a11y.Bus", "/org/a11y/bus"}, "org.a11y.Bus", "GetAddress", nullptr, "(s)");
    if (!address)
        return std::unexpected(Fault::unavailable);
    const char* location = nullptr;
    g_variant_get(address.get(), "(&s)", &location);
    auto owner = connect_bus(location);
    if (!owner)
        return std::unexpected(Fault::unavailable);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    return atspi::traverse(
        [&](const Address& node, const char* api, const char* method, GVariant* params, const char* type) {
            if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
                if (params)
                    g_variant_unref(g_variant_ref_sink(params));
                return Value(nullptr, g_variant_unref);
            }
            return query(owner.get(), node, api, method, params, type);
        },
        app, selection, stop);
}

Reading<std::vector<Control>> atspi::traverse(const Query& bus, const Target& app, const Control* selection,
                                              std::stop_token stop) {
    if (stop.stop_requested())
        return std::unexpected(Fault::cancelled);
    std::vector<Address> roots, queue;
    children(bus, {"org.a11y.atspi.Registry", "/org/a11y/atspi/accessible/root"}, roots);
    for (const auto& item : roots) {
        if (stop.stop_requested())
            return std::unexpected(Fault::cancelled);
        if (owned(bus, item, app))
            queue.push_back(item);
    }
    if (queue.empty())
        return std::unexpected(Fault::unavailable);
    std::vector<Control> out;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < queue.size(); ++i) {
        if (stop.stop_requested())
            return std::unexpected(Fault::cancelled);
        auto node = queue[i];
        auto key = node.owner + node.path;
        if (!seen.insert(key).second)
            continue;
        auto response = bus(node, "org.a11y.atspi.Accessible", "GetRoleName", nullptr, "(s)");
        if (!response)
            continue;
        const char* raw = nullptr;
        g_variant_get(response.get(), "(&s)", &raw);
        std::string_view role = raw;
        if (role == "password text" || role == "entry" || role == "text")
            continue;
        if (role == "frame" || role == "push button" || role == "button" || role == "check box" ||
            role == "radio button" || role == "menu item" || role == "link") {
            auto label = name(bus, node);
            auto [verb, index] = action(bus, node);
            Control control{key + "#" + std::to_string(index), std::string(role), label,
                            label.empty() ? "" : verb};
            if (selection && index >= 0 && !control.verb.empty() && control == *selection) {
                auto fresh = probe(app.pid);
                if (!fresh || fresh->target != app || !owned(bus, node, app))
                    return std::unexpected(Fault::changed);
                if (stop.stop_requested())
                    return std::unexpected(Fault::cancelled);
                auto reply =
                    bus(node, "org.a11y.atspi.Action", "DoAction", g_variant_new("(i)", index), "(b)");
                gboolean done = FALSE;
                if (reply)
                    g_variant_get(reply.get(), "(b)", &done);
                if (!done)
                    return std::unexpected(Fault::failed);
                return out;
            }
            out.push_back(std::move(control));
        }
        children(bus, node, queue);
    }
    if (selection)
        return std::unexpected(Fault::changed);
    return out;
}
} // namespace ii::harness::native
