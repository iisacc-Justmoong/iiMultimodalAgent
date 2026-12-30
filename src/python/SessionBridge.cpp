#include "SessionBridge.h"
#include <pybind11/stl.h>
#include <iiMultimodalAgent/agent/RuntimeMount.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <QtCore/QJsonDocument>
#include <QtCore/QFileInfo>
#include <QtCore/QDir>
#include <array>

namespace iiMultimodalAgent::python {
namespace py = pybind11;
namespace h = ii::harness;
namespace a = iiMultimodalAgent::agent;
using namespace pybind11::literals;
namespace {
// Copy only the request's wire data. It contains neither a live native object nor an approval ticket.
py::dict object(const QJsonObject& data) {
    auto bytes = QJsonDocument(data).toJson(QJsonDocument::Compact);
    return py::module_::import("json")
        .attr("loads")(py::bytes(bytes.constData(), bytes.size()))
        .cast<py::dict>();
}

/// Python callbacks execute on Engine workers. Their owning interpreter keeps the session alive
/// while execute releases the GIL. No worker owns the last reference to a Python callable.
class Model final : public a::Model {
    py::function decide;

  public:
    explicit Model(py::function callback) : decide(std::move(callback)) {}
    a::ModelReply generate(const a::ModelRequest& req, const CancellationToken& stop,
                           const TextCallback&) override {
        stop.throwIfCancelled();
        QJsonArray messages, tools;
        for (const auto& record : req.messages)
            messages.append(a::toJson(record));
        for (const auto& tool : req.tools)
            tools.append(a::toJson(tool));
        py::gil_scoped_acquire lock;
        try {
            auto turn = object({{"model", req.model},
                                {"session_id", req.contextId},
                                {"messages", messages},
                                {"tools", tools},
                                {"system_prompt", req.systemPrompt}});
            turn["stop"] = py::cast(stop);
            auto result = decide(turn).cast<h::Decision>();
            stop.throwIfCancelled();
            if (auto* answer = std::get_if<h::Answer>(&result))
                return {QString::fromStdString(answer->text)};
            const auto& call = std::get<h::Call>(result);
            return {{},
                    {{{},
                      QString::fromStdString(call.tool),
                      {{"argument", QString::fromStdString(call.argument)}}}}};
        } catch (const py::error_already_set&) {
            throw Error(ErrorCode::ConsumerFailure, "Agent model callback failed");
        }
    }
};
using Estimates = std::map<std::string, std::array<double, 4>>;

// A decoder is supplied for this call only. It receives a copy of the selected input
// and produces (timestamp in milliseconds, image MIME, owned bytes) per frame. The
// existing Engine media validator checks timestamps, MIME types and total size.
QJsonArray images(const py::object& decoder, const h::Input& input) {
    QJsonArray frames;
    auto result = decoder(input.mime, py::bytes(input.data));
    for (auto item : result) {
        if (frames.size() >= 64)
            throw py::value_error("Video requires at most 64 frames");
        auto [stamp, mime, data] = item.cast<std::tuple<double, std::string, py::bytes>>();
        auto bytes = static_cast<std::string>(data);
        auto payload = QByteArray::fromRawData(bytes.data(), static_cast<qsizetype>(bytes.size()));
        frames.append(QJsonObject{{"type", "image"},
                                  {"timestamp_ms", stamp},
                                  {"mimeType", QString::fromStdString(mime)},
                                  {"data", QString::fromLatin1(payload.toBase64())}});
    }
    return frames;
}

// One Python Engine object pins one host-selected workspace, model and private session.
// Deliberately omit shell tools, MCP discovery and instruction loading from this binding.
class Session final {
    std::shared_ptr<Model> model;
    py::object approve;
    std::unique_ptr<a::Engine> engine;
    QString id;

  public:
    Session(std::string store, std::string workspace, std::string modelId, py::function plan,
            py::object approval, std::string unit, const Estimates& estimates, std::string session)
        : model(std::make_shared<Model>(std::move(plan))), approve(std::move(approval)) {
        const auto folder = QString::fromStdString(workspace);
        const auto location = QString::fromStdString(store);
        const auto name = QString::fromStdString(modelId);
        if (!QDir::isAbsolutePath(folder) || !QDir::isAbsolutePath(location) || !QFileInfo(folder).isDir() ||
            name.trimmed().isEmpty() || (!approve.is_none() && !PyCallable_Check(approve.ptr())))
            throw py::value_error("A private session directory, workspace and model are required");
        // No web tools or host TLS defaults are requested by this binding. Qt 6.8 can
        // still probe its TLS plugins when constructing the public configuration value.
        // Never install an application singleton or change the host's log rules here.
        a::EngineOptions options{.webFetchEnabled = false, .webFetch = {.sslConfiguration = {}}};
        options.sessionsDirectory = location;
        options.skills.enabled = false;
        options.projectContext.enabled = false;
        options.compaction.automatic = false;
        options.maxToolCallsPerTurn = 1;
        options.decision.valueUnit = std::move(unit);
        for (const auto& [key, e] : estimates)
            options.decision.profiles.push_back({key, e[0], e[1], e[2], e[3]});
        if (!approve.is_none())
            options.permission = [this](const auto& call, const auto& decision, const auto& context) {
                py::gil_scoped_acquire lock;
                try {
                    auto request = a::toJson(call);
                    request["reason"] = decision.reason;
                    request["session_id"] = context.sessionId;
                    return approve(object(request)).is(py::bool_(true));
                } catch (const py::error_already_set&) {
                    return false;
                }
            };
        engine = std::make_unique<a::Engine>(model, std::make_shared<a::ToolRegistry>(),
                                             std::make_shared<a::RulePolicy>(), std::move(options));
        if (session.empty())
            id = engine->createSession(name, folder).id;
        else {
            auto original = engine->sessionMetadata(QString::fromStdString(session));
            if (original.model != name || QFileInfo(original.workingDirectory).canonicalFilePath() !=
                                              QFileInfo(folder).canonicalFilePath())
                throw py::value_error("The session belongs to a different workspace or model");
            id = original.id;
        }
    }
    /// Keep strong Python owners until the worker releases the native lease. A live stop_source
    /// cancels the same run as RunHandle.cancel(). Permission callbacks can never replace arguments.
    py::dict execute(const h::Start& start, std::shared_ptr<h::RuntimeMount> mount, int maxTurns,
                     const py::object& video) {
        a::RunResult result;
        if (start.stop.stop_requested()) {
            result.status = a::RunStatus::Cancelled;
            result.errorCode = ErrorCode::Cancelled;
            result.sessionId = id;
        } else {
            a::VideoFrames frames;
            if (!video.is_none()) {
                if (!PyCallable_Check(video.ptr()))
                    throw py::value_error("video_frames must be callable");
                frames = [&](const h::Input& item) { return images(video, item); };
            }
            auto request = a::withInputs({id}, start.inputs, std::move(frames));
            request.maxTurns = maxTurns;
            py::gil_scoped_release release;
            auto handle =
                mount ? engine->runMounted(std::move(request), mount) : engine->run(std::move(request));
            std::stop_callback cancel(start.stop, [&] { handle.cancel(); });
            result = handle.result.get();
        }
        return object(a::toJson(result));
    }
};
} // namespace

void bindSessions(py::module_& m) {
    py::class_<CancellationToken>(m, "EngineStop", py::module_local())
        .def_property_readonly("requested", &CancellationToken::isCancelled);
    py::class_<Session>(m, "Engine")
        .def(py::init<std::string, std::string, std::string, py::function, py::object, std::string,
                      const Estimates&, std::string>(),
             "sessions"_a, "workspace"_a, "model"_a, "plan"_a, py::kw_only(), "approve"_a = py::none(),
             "value_unit"_a = "", "estimates"_a = Estimates{}, "session_id"_a = "")
        .def("execute", &Session::execute, "request"_a, "mount"_a = nullptr, "max_turns"_a = 32,
             py::kw_only(), "video_frames"_a = py::none());
}
} // namespace iiMultimodalAgent::python
