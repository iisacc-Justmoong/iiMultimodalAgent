#include "State.h"
#include <algorithm>
#include <charconv>
#include <set>

namespace ii::harness::detail {
namespace {
// Deny dominates. A plug-in cannot avoid an observation prompt by asking for a snapshot in its job.
Grant intersect(Grant a, Grant b) {
    if (a == Grant::deny || b == Grant::deny)
        return Grant::deny;
    return a == Grant::allow && b == Grant::allow ? Grant::allow : Grant::ask;
}

// Require one canonical positive decimal argument. Trailing text, overflow and signs fail closed.
std::optional<std::size_t> workers(const State& state, std::string_view value) {
    if (value.empty() || value.front() == '0')
        return {};
    std::size_t count = 0;
    auto end = value.data() + value.size();
    auto parsed = std::from_chars(value.data(), end, count);
    if (parsed.ec != std::errc{} || parsed.ptr != end || count > state.config.max_workers ||
        count > state.core.stats().capacity)
        return {};
    return count;
}

// Keep external control names inside JSON strings, including control bytes.
std::string quote(std::string_view text) {
    constexpr std::string_view hex = "0123456789abcdef";
    std::string out = "\"";
    for (unsigned char ch : text) {
        if (ch < 32) {
            out += "\\u00";
            out += hex[ch >> 4];
            out += hex[ch & 15];
        } else {
            if (ch == '"' || ch == '\\')
                out += '\\';
            out += static_cast<char>(ch);
        }
    }
    return out + '"';
}

// Never publish an internal process handle, pointer or accessibility path as an action argument.
std::string token(std::uint64_t revision, std::size_t index) {
    return std::to_string(revision) + "." + std::to_string(index + 1);
}

Status translate(Fault fault) {
    switch (fault) {
    case Fault::changed:
        return Status::stale;
    case Fault::denied:
        return Status::denied;
    case Fault::unavailable:
        return Status::unavailable;
    case Fault::cancelled:
        return Status::cancelled;
    default:
        return Status::failed;
    }
}

// A single process is sampled before consulting its UI. A denied surface still permits
// process-only evidence. An identity change discards the entire observation.
std::expected<Reply, Status> desktop(State& state, const Action& action, std::stop_token stop) {
    const auto& review = action.review;
    const auto& app = *review.target;
    const auto& adapter = state.config.desktop;
    // The prepared action owns its reviewed copy. Retire the previous observation before
    // any provider can fail, including when the durable engine continues after an error.
    state.controls.clear();
    auto process = adapter.probe(app.pid);
    if (!process)
        return std::unexpected(translate(process.error()));
    if (process->target != app)
        return std::unexpected(Status::stale);
    if (stop.stop_requested())
        return std::unexpected(Status::cancelled);
    auto items = adapter.controls ? adapter.controls(app, stop)
                                  : Reading<std::vector<Control>>(std::unexpected(Fault::unavailable));
    if (stop.stop_requested() || (!items && items.error() == Fault::cancelled))
        return std::unexpected(Status::cancelled);
    if (!items && items.error() == Fault::changed)
        return std::unexpected(Status::stale);
    if (items) {
        if (items->size() > 256)
            return std::unexpected(Status::limit);
        std::set<std::string> keys;
        for (const auto& item : *items)
            if (item.key.empty() || item.key.size() > 2048 || item.label.size() > 1024 ||
                item.role.size() > 128 || item.verb.size() > 64 || !text_valid(item.key) ||
                !text_valid(item.label) || !text_valid(item.role) || !text_valid(item.verb) ||
                !keys.insert(item.key).second)
                return std::unexpected(Status::invalid);
    }
    // The app can exit while a provider traverses its tree. Check both read and write paths
    // before any label reaches the model or a reviewed operation reaches the platform.
    if (adapter.controls) {
        auto fresh = adapter.probe(app.pid);
        if (!fresh || fresh->target != app)
            return std::unexpected(Status::stale);
        if (stop.stop_requested())
            return std::unexpected(Status::cancelled);
    }
    if (review.control) {
        if (!items)
            return std::unexpected(translate(items.error()));
        if (std::ranges::find(*items, *review.control) == items->end())
            return std::unexpected(Status::stale);
        auto outcome = adapter.perform(app, *review.control, stop);
        if (!outcome)
            return std::unexpected(translate(outcome.error()));
        return Reply{action.receipt};
    }
    ++state.revision;
    auto surface = items                            ? "available"
                   : items.error() == Fault::denied ? "denied"
                   : items.error() == Fault::failed ? "failed"
                                                    : "unavailable";
    std::string text = "{\"pid\":" + std::to_string(app.pid) + ",\"name\":" + quote(app.name) +
                       ",\"threads\":" + (process->threads ? std::to_string(process->threads) : "null") +
                       ",\"surface\":" + quote(surface) + ",\"controls\":[";
    for (std::size_t i = 0; items && i < items->size(); ++i) {
        const auto& item = (*items)[i];
        if (i)
            text += ',';
        text += "{\"role\":" + quote(item.role) + ",\"label\":" + quote(item.label);
        if (!item.verb.empty() && adapter.perform && state.config.act != Grant::deny)
            text += ",\"verb\":" + quote(item.verb) + ",\"id\":" + quote(token(state.revision, i));
        text += '}';
    }
    text += "]}";
    if (text.size() > state.config.max_bytes)
        return std::unexpected(Status::limit);
    // Commit only controls from an observation that can be returned to the caller.
    if (items)
        state.controls = std::move(*items);
    return Reply{std::move(text)};
}

// Serialize only aggregate counters. No queues, tasks, session handles or objects cross this boundary.
std::string describe(const Snapshot& value) {
    std::string result = "{";
    for (const auto& [key, count] : runtime_counters(value)) {
        if (result.size() > 1)
            result += ',';
        result += quote(key) + ":" + std::to_string(count);
    }
    return result + "}";
}
} // namespace

std::vector<Tool> catalog(const State& state) {
    const auto& c = state.config;
    std::vector<Tool> tools;
    if (c.inspect != Grant::deny) {
        tools.push_back({"runtime.inspect", "Read Core counters. Empty argument."});
        tools.push_back({"runtime.queues", "Read per-queue counters. Empty argument."});
    }
    if (c.resize != Grant::deny && c.max_workers)
        tools.push_back({"runtime.resize",
                         "Set worker count. Decimal 1 to " +
                             std::to_string(std::min(c.max_workers, state.core.stats().capacity)) + "."});
    if (c.target && c.observe != Grant::deny) {
        tools.push_back(
            {"process.inspect", "Read the selected process and its semantic controls. Empty argument."});
        if (c.act != Grant::deny && c.desktop.controls && c.desktop.perform)
            tools.push_back({"process.act", "Use an id from the latest process.inspect result, once."});
    }
    for (const auto& [_, slot] : state.installed)
        if (slot.grant != Grant::deny && (slot.access == Access::none || c.inspect != Grant::deny))
            tools.push_back(slot.tool);
    return tools;
}

Grant grantFor(const State& state, const std::string& name) {
    const auto& c = state.config;
    if (name == "runtime.inspect" || name == "runtime.queues")
        return c.inspect;
    if (name == "runtime.resize")
        return c.resize;
    if (name == "process.inspect")
        return c.observe;
    if (name == "process.act")
        return c.act;
    auto item = state.installed.find(name);
    if (item == state.installed.end())
        return Grant::deny;
    const auto& slot = item->second;
    return slot.access == Access::none ? slot.grant : intersect(slot.grant, c.inspect);
}

std::expected<Action, Status> prepare(const State& state, Call call) {
    const auto& c = state.config;
    if (std::ranges::find(state.tools, call.tool, &Tool::name) == state.tools.end())
        return std::unexpected(Status::denied);
    Review review{std::move(call), {}, Access::none, {}, {}};
    const auto& [name, arg] = review.call;
    const auto grant = grantFor(state, name);
    if (name == "runtime.resize") {
        if (!workers(state, arg))
            return std::unexpected(Status::invalid);
        review.access = Access::control;
        auto receipt = "workers=" + arg;
        return Action{std::move(review), grant, std::move(receipt)};
    }
    if (name == "runtime.inspect" || name == "runtime.queues") {
        if (!arg.empty())
            return std::unexpected(Status::invalid);
        review.access = Access::read;
        return Action{std::move(review), grant};
    }
    if (name == "process.inspect") {
        if (!arg.empty())
            return std::unexpected(Status::invalid);
        review.target = c.target;
        return Action{std::move(review), grant};
    }
    if (name == "process.act") {
        for (std::size_t i = 0; i < state.controls.size(); ++i)
            if (arg == token(state.revision, i) && !state.controls[i].verb.empty()) {
                review.target = c.target;
                review.control = state.controls[i];
                return Action{std::move(review), grant, "action accepted"};
            }
        return std::unexpected(Status::stale);
    }
    const auto& slot = state.installed.at(name);
    review.access = slot.access;
    return Action{std::move(review), grant};
}

std::expected<Reply, Status> dispatch(State& state, const Action& action, std::stop_token stop) {
    const auto& review = action.review;
    const auto& [name, arg] = review.call;
    if (name == "runtime.inspect")
        return Reply{describe(snapshot(state))};
    if (name == "runtime.queues") {
        std::string out = "[";
        for (const auto& queue : state.core.queue_stats()) {
            if (out.size() > 1)
                out += ',';
            out += "{\"index\":" + std::to_string(queue.index) +
                   ",\"capacity\":" + std::to_string(queue.capacity) +
                   ",\"pending\":" + std::to_string(queue.pending) +
                   ",\"ready\":" + std::to_string(queue.ready) +
                   ",\"active\":" + std::to_string(queue.active) +
                   ",\"executed\":" + std::to_string(queue.executed) +
                   ",\"submitted\":" + std::to_string(queue.submitted) +
                   ",\"cancelled\":" + std::to_string(queue.cancelled) +
                   ",\"cross_queue\":" + std::to_string(queue.cross_queue) + "}";
            // Shared dispatcher limits a single result. Only the in-memory driver owns
            // the additional transcript budget. A durable run has its own session.
            if (out.size() >= state.config.max_bytes)
                return std::unexpected(Status::limit);
        }
        return Reply{out + "]"};
    }
    if (name == "runtime.resize") {
        const auto count = workers(state, arg);
        if (!count)
            return std::unexpected(Status::invalid);
        if (!state.core.resize_workers(*count))
            return std::unexpected(Status::failed);
        return Reply{action.receipt};
    }
    if (review.target)
        return desktop(state, action, stop);
    Invocation job{arg, {}, stop};
    if (review.access != Access::none)
        job.snapshot = snapshot(state);
    return state.installed.at(name).invoke(job);
}
} // namespace ii::harness::detail
