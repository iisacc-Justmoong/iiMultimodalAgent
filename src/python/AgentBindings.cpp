#include <iiMultimodalAgent/agent/Harness.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include "SessionBridge.h"

namespace py = pybind11;
using namespace pybind11::literals;
using namespace ii::harness;
namespace {
// A Python host may mount multiple independent sessions on the same native runtime.
// Core alone runs on the pump thread. Durable callbacks acquire the GIL on Engine workers.
struct Host final {
    ii::runtime::Runtime core;
    ii::runtime::EventLoop loop;
    ii::runtime::Thread pump;
    Host(std::size_t workers, std::size_t capacity) : core({.workers = workers, .capacity = capacity}) {
        if (!pump.start(loop))
            throw std::runtime_error("Could not start Core monitor");
    }
};
struct Approval final {
    Permit ticket;
};

// Copy, never export references to ephemeral history spans or native control handles.
py::dict counters(const Snapshot& view) {
    return py::cast(runtime_counters(view)).cast<py::dict>();
}

py::dict describe(const Review& review) {
    py::dict value("tool"_a = review.call.tool, "argument"_a = review.call.argument,
                   "access"_a = review.access, "origin"_a = review.origin);
    if (review.target)
        value["target"] = py::dict("pid"_a = review.target->pid, "birth"_a = review.target->birth,
                                   "name"_a = review.target->name);
    if (review.control)
        value["control"] = py::dict("role"_a = review.control->role, "label"_a = review.control->label,
                                    "verb"_a = review.control->verb);
    return value;
}

// The planner cannot provide a ticket or executable handler. All media crosses as owned bytes.
py::dict context(const Turn& turn) {
    py::list history, tools;
    for (const auto& record : turn.history) {
        if (auto* batch = std::get_if<std::vector<Input>>(&record)) {
            py::list inputs;
            for (const auto& item : *batch)
                inputs.append(
                    py::dict("kind"_a = item.kind, "mime"_a = item.mime, "data"_a = py::bytes(item.data)));
            history.append(py::dict("inputs"_a = inputs));
        } else if (auto* exchange = std::get_if<Exchange>(&record)) {
            history.append(py::dict("tool"_a = exchange->call.tool, "argument"_a = exchange->call.argument,
                                    "result"_a = exchange->result));
        } else
            history.append(py::dict("answer"_a = std::get<Answer>(record).text));
    }
    for (const auto& tool : turn.tools)
        tools.append(py::dict("name"_a = tool.name, "description"_a = tool.description));
    return py::dict("run"_a = turn.run, "step"_a = turn.step, "history"_a = history, "tools"_a = tools,
                    "stop"_a = turn.stop);
}

py::dict output(Result result) {
    py::list events;
    for (const auto& event : result.events)
        events.append(py::dict("run"_a = event.run, "step"_a = event.step, "phase"_a = event.phase,
                               "tool"_a = event.tool));
    py::dict value("status"_a = result.status, "text"_a = result.text, "events"_a = events);
    if (result.snapshot)
        value["snapshot"] = counters(*result.snapshot);
    if (result.pending) {
        value["pending"] = describe(*result.pending);
        value["ticket"] = py::cast(Approval{result.pending->ticket});
    }
    return value;
}

// PID selection and dynamic veto belong to the host. The model gets neither API.
std::shared_ptr<Harness> mount(Host& host, py::object planner, Grant inspect, Grant resize,
                               std::size_t max_workers, std::uint32_t pid, Grant observe, Grant act,
                               py::object authorize, std::size_t max_steps, std::size_t max_bytes,
                               std::size_t max_history) {
    Config config;
    config.inspect = inspect;
    config.resize = resize;
    config.max_workers = max_workers;
    config.observe = observe;
    config.act = act;
    config.max_steps = max_steps;
    config.max_history = max_history;
    config.max_bytes = max_bytes;
    if (!planner.is_none())
        config.model = [planner = planner.cast<py::function>()](const Turn& turn) {
            return planner(context(turn)).cast<Decision>();
        };
    if (!authorize.is_none())
        config.authorize = [veto = authorize.cast<py::function>()](const Review& review) {
            py::gil_scoped_acquire guard;
            try {
                return veto(describe(review)).is(py::bool_(true));
            } catch (const py::error_already_set&) {
                return false;
            }
        };
    if (pid) {
        config.desktop = native_desktop();
        auto process = config.desktop.probe(pid);
        if (!process)
            throw py::value_error("Could not identify the selected process");
        config.target = process->target;
    }
    return std::make_shared<Harness>(host.core, host.loop, std::move(config));
}
} // namespace

PYBIND11_MODULE(iiMultimodalAgent, m) {
    py::enum_<Kind>(m, "Kind")
        .value("text", Kind::text)
        .value("image", Kind::image)
        .value("audio", Kind::audio)
        .value("video", Kind::video)
        .value("structured", Kind::structured)
        .value("resource", Kind::resource)
        .value("pointer", Kind::pointer)
        .value("keyboard", Kind::keyboard)
        .value("touch", Kind::touch)
        .value("runtime", Kind::runtime)
        .value("application", Kind::application);
    py::enum_<Status>(m, "Status")
        .value("ready", Status::ready)
        .value("completed", Status::completed)
        .value("waiting", Status::waiting)
        .value("denied", Status::denied)
        .value("invalid", Status::invalid)
        .value("stale", Status::stale)
        .value("busy", Status::busy)
        .value("limit", Status::limit)
        .value("cancelled", Status::cancelled)
        .value("unavailable", Status::unavailable)
        .value("failed", Status::failed);
    py::enum_<Phase>(m, "Phase")
        .value("model", Phase::model)
        .value("requested", Phase::requested)
        .value("approved", Phase::approved)
        .value("dispatch", Phase::dispatch)
        .value("result", Phase::result)
        .value("finished", Phase::finished);
    py::enum_<Grant>(m, "Grant")
        .value("deny", Grant::deny)
        .value("ask", Grant::ask)
        .value("allow", Grant::allow);
    py::enum_<Access>(m, "Access")
        .value("none", Access::none)
        .value("read", Access::read)
        .value("control", Access::control);
    py::class_<Approval>(m, "Approval");
    py::class_<std::stop_source>(m, "Cancellation", py::module_local())
        .def(py::init<>())
        .def("cancel", &std::stop_source::request_stop);
    py::class_<std::stop_token>(m, "Stop", py::module_local())
        .def_property_readonly("requested", &std::stop_token::stop_requested);
    py::class_<Input>(m, "Input").def(py::init([](Kind kind, std::string mime, py::bytes data) {
        return Input{kind, std::move(mime), static_cast<std::string>(data)};
    }));
    py::class_<Start>(m, "Start")
        .def(py::init([](std::vector<Input> inputs, std::optional<std::stop_source> stop) {
                 return Start{std::move(inputs), stop ? stop->get_token() : std::stop_token{}};
             }),
             "inputs"_a, "stop"_a = py::none());
    py::class_<Resolve>(m, "Resolve")
        .def(py::init([](const Approval& ticket, bool approve) { return Resolve{ticket.ticket, approve}; }),
             "ticket"_a, py::arg("approve").noconvert());
    py::class_<Observe>(m, "Observe").def(py::init<>());
    py::class_<Cancel>(m, "Cancel").def(py::init<>());
    py::class_<Reset>(m, "Reset").def(py::init<>());
    py::class_<Remove>(m, "Remove").def(py::init<std::string>());
    py::class_<Answer>(m, "Answer").def(py::init<std::string>());
    py::class_<Call>(m, "Call").def(py::init<std::string, std::string>());
    py::class_<Reply>(m, "Reply")
        .def(py::init<std::string, std::optional<std::size_t>, bool>(), "text"_a, "workers"_a = py::none(),
             "success"_a = true);
    py::class_<Slot>(m, "Slot").def(py::init(
        [](std::string name, std::string description, Grant grant, Access access, py::function invoke) {
            return Slot{{std::move(name), std::move(description)},
                        grant,
                        access,
                        [invoke = std::move(invoke)](const Invocation& item) {
                            py::gil_scoped_acquire guard;
                            py::dict job("argument"_a = item.argument, "stop"_a = item.stop);
                            if (item.snapshot)
                                job["snapshot"] = counters(*item.snapshot);
                            try {
                                return invoke(job).cast<Reply>();
                            } catch (const py::error_already_set&) {
                                return Reply{"Python tool failed", {}, false};
                            }
                        }};
        }));
    py::class_<Host>(m, "Host").def(py::init<std::size_t, std::size_t>(), "workers"_a = 0,
                                    "capacity"_a = 256);
    py::class_<Harness, std::shared_ptr<Harness>>(m, "RuntimeMount")
        .def(py::init(&mount), py::keep_alive<1, 2>(), "host"_a, "model"_a = py::none(), py::kw_only(),
             "inspect"_a = Grant::deny, "resize"_a = Grant::deny, "max_workers"_a = 0, "pid"_a = 0,
             "observe"_a = Grant::deny, "act"_a = Grant::deny, "authorize"_a = py::none(), "max_steps"_a = 16,
             "max_bytes"_a = 8 * 1024 * 1024, "max_history"_a = 256)
        .def("execute",
             [](Harness& host, Request request) { return output(host.execute(std::move(request))); });
    m.attr("Harness") = m.attr("RuntimeMount");
    iiMultimodalAgent::python::bindSessions(m);
}
