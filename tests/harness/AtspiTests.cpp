#include "../../src/Agent/Harness/LinuxDesktop.h"
#include <stdexcept>
#include <iostream>
#include <stop_token>

namespace ii::harness::native {
// Supply only the simulated target. This test executable does not connect to a session bus.
Reading<Process> probe(std::uint32_t pid) {
    return Process{{pid, 99, "fixture"}, 2};
}
} // namespace ii::harness::native

int main() try {
    using namespace ii::harness;
    using namespace ii::harness::native::atspi;
    int dispatches = 0;
    bool changed = false;
    const Target app{77, 99, "fixture"};
    Query bus = [&](const Address& item, const char*, const char* verb, GVariant* args,
                    const char* signature) {
        Value parameters(args ? g_variant_ref_sink(args) : nullptr, g_variant_unref);
        std::string_view method = verb;
        GVariant* result = nullptr;
        if (item.owner == ":1.8")
            throw std::runtime_error("read a different process");
        if (method == "GetChildren") {
            GVariantBuilder children;
            g_variant_builder_init(&children, G_VARIANT_TYPE("a(so)"));
            if (item.owner == "org.a11y.atspi.Registry") {
                g_variant_builder_add(&children, "(so)", ":1.8", "/other");
                g_variant_builder_add(&children, "(so)", ":1.7", "/app");
            } else if (item.path == "/app") {
                g_variant_builder_add(&children, "(so)", ":1.7", "/secret");
                g_variant_builder_add(&children, "(so)", ":1.7", "/button");
                g_variant_builder_add(&children, "(so)", ":1.8", "/foreign");
                g_variant_builder_add(&children, "(so)", ":1.7", "/app");
            }
            result = g_variant_new("(a(so))", &children);
        } else if (method == "GetConnectionUnixProcessID") {
            const char* owner = nullptr;
            g_variant_get(args, "(&s)", &owner);
            result = g_variant_new("(u)", std::string_view(owner) == ":1.7" ? 77u : 88u);
        } else if (method == "GetRoleName") {
            result = g_variant_new("(s)", item.path == "/app"      ? "application"
                                          : item.path == "/secret" ? "password text"
                                                                   : "push button");
        } else if (item.path != "/button")
            throw std::runtime_error("read a protected label");
        else if (method == "Get")
            result = g_variant_new("(v)", g_variant_new_string(changed ? "Close" : "Save"));
        else if (method == "GetActions") {
            GVariantBuilder actions;
            g_variant_builder_init(&actions, G_VARIANT_TYPE("a(sss)"));
            g_variant_builder_add(&actions, "(sss)", "click", "Save", "");
            result = g_variant_new("(a(sss))", &actions);
        } else if (method == "DoAction") {
            ++dispatches;
            result = g_variant_new("(b)", TRUE);
        }
        if (!result || !g_variant_is_of_type(result, G_VARIANT_TYPE(signature)))
            throw std::runtime_error("invalid D-Bus query");
        return Value(g_variant_ref_sink(result), g_variant_unref);
    };
    auto controls = traverse(bus, app, nullptr);
    if (!controls || controls->size() != 1 || controls->front().label != "Save" || dispatches)
        return 1;
    if (!traverse(bus, app, &controls->front()) || dispatches != 1)
        return 2;
    changed = true;
    if (traverse(bus, app, &controls->front()) || dispatches != 1)
        return 3;
    // A cancellation racing with the last bus owner check must not reach DoAction.
    changed = false;
    std::stop_source stop;
    bool found = false;
    Query interrupt = [&](const Address& node, const char* api, const char* method, GVariant* params,
                          const char* signature) {
        auto reply = bus(node, api, method, params, signature);
        if (std::string_view(method) == "GetActions")
            found = true;
        if (found && std::string_view(method) == "GetConnectionUnixProcessID")
            stop.request_stop();
        return reply;
    };
    const auto cancelled = traverse(interrupt, app, &controls->front(), stop.get_token());
    if (cancelled || cancelled.error() != Fault::cancelled || dispatches != 1)
        return 5;
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 4;
}
