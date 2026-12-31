#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiSDKCore/Core/Time/Utc.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <vector>
#include <set>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <memory>
#include <AgentFiles.h>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/ShellTasks.h>
#include <iiMultimodalAgent/agent/ShellProcess.h>
#include <iiMultimodalAgent/agent/SessionOwners.h>
#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace iiMultimodalAgent::agent {
namespace {
const auto privateFile = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
const auto privateDirectory = privateFile | std::filesystem::perms::owner_exec;
void require(bool ok, const std::string& message, ErrorCode code = ErrorCode::InvalidArgument) { if (!ok) throw Error(code, message); }
bool sessionValid(const std::string& id) { return !id.empty() && id.size() <= 512 && !id.contains('\0'); }
bool taskValid(const std::string& id) { static const agent_text::Pattern pattern("\\Ash-[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\\z"); return pattern.search(id).matched(); }
bool active(const ii::json::Object& metadata) { return metadata["status"] == "pending" || metadata["status"] == "running"; }
std::int64_t now() { return ii::core::unix_millis(std::chrono::system_clock::now()); }
ii::json::Object schema(ii::json::Object fields, ii::json::Array required = {}) {
    return {{"type", "object"}, {"properties", fields}, {"required", required}, {"additionalProperties", false}};
}
ii::json::Object integer(std::int64_t minimum, std::int64_t maximum) { return {{"type", "integer"}, {"minimum", double(minimum)}, {"maximum", double(maximum)}}; }
ii::json::Object taskSchema(bool stored) {
    const ii::json::Object string{{"type", "string"}}, nullableInteger{{"type", ii::json::Array{"integer", "null"}}};
    ii::json::Object fields{{"task_id", ii::json::Object{{"type", "string"}, {"pattern", "^sh-[0-9a-f-]{36}$"}}},
        {"task_type", ii::json::Object{{"const", "local_bash"}}}, {"run_id", string}, {"command", ii::json::Object{{"type", "string"}, {"maxLength", 65536}}},
        {"description", ii::json::Object{{"type", "string"}, {"maxLength", 4096}}},
        {"status", ii::json::Object{{"enum", ii::json::Array{"pending", "running", "completed", "failed", "killed", "interrupted"}}}},
        {"created_at", integer(0, 9007199254740991LL)}, {"started_at", nullableInteger}, {"finished_at", nullableInteger},
        {"exitCode", nullableInteger}, {"output_bytes", integer(0, 64 * 1024 * 1024)}, {"timeout_ms", integer(1, 86400000)},
        {"error_code", string}, {"error", string}, {"persisted", ii::json::Object{{"type", "boolean"}}}};
    ii::json::Array required{"task_id", "task_type", "run_id", "description", "status", "created_at", "started_at", "finished_at",
        "exitCode", "output_bytes", "timeout_ms", "error_code", "error"};
    if (stored) {
        fields["schema"] = ii::json::Object{{"const", "iisacc.agent.shell/1"}};
        fields["session_id"] = ii::json::Object{{"type", "string"}, {"minLength", 1}, {"maxLength", 512}};
        fields["working_directory"] = string;
        for (const auto* key : {"schema", "session_id", "working_directory", "command"}) required.push_back(std::string(key));
    } else {
        fields["output_file"] = string; required.push_back("output_file");
        fields["output"] = string; fields["output_base64"] = string;
        fields["offset"] = fields["next_offset"] = integer(0, 64 * 1024 * 1024);
        fields["has_more"] = ii::json::Object{{"type", "boolean"}};
    }
    return schema(fields, required);
}
void validateRecord(const ii::json::Object& value) {
    static const auto validator = [] {
        auto r = std::make_unique<ToolRegistry>(); Tool tool; tool.definition.name = "ShellState";
        tool.definition.inputSchema = taskSchema(true); tool.execute = [](const auto&, const auto&) { return ToolResult{}; };
        r->add(std::move(tool)); return r;
    }();
    try { validator->validateInput("ShellState", value); }
    catch (const Error&) { throw Error(ErrorCode::ProtocolError, "Corrupt shell task record fields"); }
}
ToolResult result(ii::json::Object data) { return {std::string(ii::json::serialize(data)), std::move(data)}; }
}
class ShellTasks::Impl {
public:
    struct Job {
        mutable std::mutex mutex;
        std::condition_variable changed;
        ii::json::Object metadata;
        std::string directory;
        CancellationToken cancel;
        std::thread worker;
        bool ready = false, done = false;
    };
    std::string workspace, directory;
    ShellTaskOptions options;
    mutable std::mutex mutex;
    std::mutex joining;
    std::map<std::string, std::shared_ptr<Job>> jobs;
    std::unique_ptr<iiFileProvider::native::FileLease> lock;
    std::unique_ptr<detail::SessionOwners> owners;
    bool closing = false;
    static std::string outputPath(const Job& job) { return iiFileProvider::fsio::PathInfo(job.directory).join("output.log"); }
    static void save(const Job& job) {
        const auto path = iiFileProvider::fsio::PathInfo(job.directory).join("state.json");
        require(!iiFileProvider::fsio::PathInfo(path).linked(), "Shell task state must not be a symlink", ErrorCode::StorageFailure);
        const auto bytes = ii::json::serialize(job.metadata) + '\n';
        iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(path); 
        require(agent_files::stage(file,filePathForSave) && file.setPermissions(privateFile) && agent_files::write(file.device(),bytes) == bytes.size() && file.commit().succeeded,
            "Cannot publish shell task state", ErrorCode::StorageFailure);
    }
    static ii::json::Object view(const Job& job) {
        auto value = job.metadata; value.erase("schema"); value.erase("session_id"); value.erase("working_directory");
        value["output_file"] = outputPath(job); return value;
    }
    std::shared_ptr<Job> find(const std::string& session, const std::string& id) const {
        std::lock_guard guard(mutex);return findLocked(session,id);
    }
    std::shared_ptr<Job> findLocked(const std::string& session,const std::string& id) const {
        require(sessionValid(session) && taskValid(id), "Invalid shell task identity");
        const auto found = jobs.find(id);
        require(found != jobs.end(), "Shell task not found", ErrorCode::NotFound);
        std::lock_guard item(found->second->mutex);
        require(owners->owner(id,found->second->metadata["session_id"].text()) == session, "Shell task not found", ErrorCode::NotFound);
        return found->second;
    }
    Impl(std::string root, std::string state, ShellTaskOptions o) : options(o) {
#if (!(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)) || TARGET_OS_IPHONE || defined(__ANDROID__)
        throw Error(ErrorCode::RuntimeUnavailable, "Background shell tasks currently require a desktop host");
#endif
        require(o.maxConcurrent > 0 && o.maxConcurrent <= 64 && o.maxRecords > 0 && o.maxRecords <= 10000
            && o.maxOutputBytes >= 1024 && o.maxOutputBytes <= 64 * 1024 * 1024 && o.maxRuntimeMs > 0 && o.maxRuntimeMs <= 86400000,
            "Invalid shell task limits");
        workspace = iiFileProvider::fsio::PathInfo(root).canonical();
        require(!workspace.empty() && iiFileProvider::fsio::PathInfo(workspace).directory(), "Shell workspace must exist");
        require(!ii::core::trim_ascii(state).empty() && !iiFileProvider::fsio::PathInfo(state).linked() && iiFileProvider::fsio::ensureDirectory(state), "Cannot create shell state directory", ErrorCode::StorageFailure);
        directory = iiFileProvider::fsio::PathInfo(state).canonical();
        require(directory != workspace && !workspace.starts_with(directory + '/'), "Shell state cannot contain the workspace");
        require(!directory.empty() && iiFileProvider::fsio::setMode(directory, privateDirectory), "Cannot make shell state private", ErrorCode::StorageFailure);
        const auto lockPath = iiFileProvider::fsio::PathInfo(directory).join("shell.lock");
        require(!iiFileProvider::fsio::PathInfo(lockPath).linked(), "Shell state lock must not be a symlink", ErrorCode::StorageFailure);
        lock = std::make_unique<iiFileProvider::native::FileLease>(lockPath); require(lock->acquire(), "Shell state is already owned or inaccessible", ErrorCode::AlreadyExists);
        owners=std::make_unique<detail::SessionOwners>(iiFileProvider::fsio::PathInfo(directory).join("session-owners.json"),options.maxRecords);
        const auto entries = iiFileProvider::fsio::PathInfo(directory).children({.prefix="sh-"});
        require(entries.size() <= o.maxRecords, "Shell history exceeds configured record capacity", ErrorCode::ResourceLimit);
        for (const auto& entry : entries) {
            require(taskValid(entry.name()) && entry.directory() && !entry.linked()
                && entry.canonical() == entry.absolute(), "Invalid shell task directory", ErrorCode::StorageFailure);
            auto job = std::make_shared<Job>(); job->directory = entry.absolute();
            const auto path = iiFileProvider::fsio::PathInfo(job->directory).join("state.json"); iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);
            require(!iiFileProvider::fsio::PathInfo(path).linked() && iiFileProvider::fsio::PathInfo(path).regular() && agent_files::openRead(file,filePathForIO), "Cannot read shell state", ErrorCode::StorageFailure);
            const auto bytes = agent_files::read(file,1024 * 1024 + 1); 
            const auto doc = ii::json::read_document(bytes).value_or(ii::json::Item{}); auto m = doc.object();
            validateRecord(m);
            require(bytes.size() <= 1024 * 1024 && (file.pos()==file.size()) && doc.is_object()
                && m["schema"] == "iisacc.agent.shell/1" && m["task_id"] == entry.name() && m["task_type"] == "local_bash"
                && m["working_directory"] == workspace && sessionValid(m["session_id"].text())
                && m["command"].is_text() && m["command"].text().size() <= 65536 && m["description"].is_text()
                && m["description"].text().size() <= 4096 && m["created_at"].is_number()
                && std::set<std::string>{"pending", "running", "completed", "failed", "killed", "interrupted"}.contains(m["status"].text()),
                "Corrupt shell task state", ErrorCode::ProtocolError);
            file.close();
            const auto output = outputPath(*job); const iiFileProvider::fsio::PathInfo outputInfo(output);
            require(outputInfo.regular() && !outputInfo.linked() && outputInfo.bytes() <= 64 * 1024 * 1024,
                "Invalid shell output file", ErrorCode::StorageFailure);
            const bool recover = active(m);
            require(recover || m["output_bytes"].number() == outputInfo.bytes(), "Shell output changed after completion", ErrorCode::ProtocolError);
            m["output_bytes"] = double(outputInfo.bytes());
            if (recover) {
                m["status"] = "interrupted"; m["finished_at"] = double(now()); m["exitCode"] = nullptr;
                m["error_code"] = "host_interrupted";
                m["error"] = "Previous host stopped without a terminal record; process outcome is unknown. No command was restarted or PID signalled.";
            }
            job->metadata = m; job->ready = job->done = true; if (recover) save(*job); jobs.emplace(entry.name(), job);
        }
        std::set<std::string> ids;for(const auto& [id,_]:jobs)ids.insert(id);owners->validateKnown(ids);
    }
    void execute(const std::shared_ptr<Job>& job) noexcept {
        std::string status = "failed", errorCode, errorText; ii::json::Item exitCode(nullptr);
        try {
            iiFileProvider::native::Device output(false); const auto outputPathForIO=iiFileProvider::fsio::path(outputPath(*job));
            output.open(outputPathForIO,{.write=true,.append=true,.noFollow=true});require(output.isOpen(),"Cannot open shell output",ErrorCode::StorageFailure);
            std::string command,cwd; int timeout;
            { std::lock_guard guard(job->mutex); command = job->metadata["command"].text();cwd=job->metadata["working_directory"].text(); timeout = job->metadata["timeout_ms"].int32(); }
            const auto value = detail::shellProcess(cwd, command, timeout, job->cancel, [&] {
                std::lock_guard guard(job->mutex); job->metadata["status"] = "running"; job->metadata["started_at"] = double(now());
                save(*job); job->ready = true; job->changed.notify_all();
            }, [&](const std::string& bytes, bool) {
                std::lock_guard guard(job->mutex);
                const auto size = std::int64_t(job->metadata["output_bytes"].number());
                const auto count = std::min<std::int64_t>(bytes.size(), options.maxOutputBytes - size);
            require(count>=0&&output.write(bytes.data(),count)==count,"Cannot store shell output",ErrorCode::StorageFailure);output.flush();require(!output.failed(),"Cannot flush shell output",ErrorCode::StorageFailure);
                job->metadata["output_bytes"] = double(size + count); job->changed.notify_all();
                require(count == bytes.size(), "Shell output exceeds its configured byte limit", ErrorCode::ResourceLimit);
            });
            if (!value.crashed) exitCode = value.code;
            status = !value.crashed && value.code == 0 ? "completed" : "failed";
            if (status == "failed") {
                errorCode = "runtime_failure";
                errorText = value.crashed ? "Shell process terminated abnormally" : "Shell exited unsuccessfully";
            }
        } catch (const Error& error) {
            errorCode = enumName(error.code()); errorText = std::string(error.what()); status = error.code() == ErrorCode::Cancelled ? "killed" : "failed";
        } catch (const std::exception& error) { errorCode = "runtime_failure"; errorText = std::string(error.what()); }
        catch (...) { errorCode = "runtime_failure"; errorText = "Unknown shell worker failure"; }
        std::lock_guard guard(job->mutex);
        job->metadata["status"] = status; job->metadata["exitCode"] = exitCode; job->metadata["finished_at"] = double(now());
        job->metadata["error_code"] = errorCode; job->metadata["error"] = errorText;
        try { save(*job); }
        catch (const std::exception& error) {
            job->metadata["status"] = "failed"; job->metadata["error_code"] = "storage_failure";
            job->metadata["error"] = std::string(error.what()); job->metadata["persisted"] = false;
        }
        job->ready = job->done = true; job->changed.notify_all();
    }
    void close() {
        std::lock_guard join(joining); std::vector<std::shared_ptr<Job>> all;
        { std::lock_guard guard(mutex); closing = true; for (const auto& [id, job] : jobs) { job->cancel.cancel(); all.push_back(job); } }
        for (const auto& job : all) if (job->worker.joinable()) job->worker.join();
        if (lock) lock->release();
    }
};
ShellTasks::ShellTasks(std::string root, std::string state, ShellTaskOptions options) : d(std::make_unique<Impl>(std::move(root), std::move(state), options)) {}
ShellTasks::~ShellTasks() { d->close(); }
std::string ShellTasks::workspace() const { return d->workspace; }
void ShellTasks::close() { d->close(); }
ii::json::Object ShellTasks::start(const ToolContext& context, std::string command, std::string description, int timeoutMs) {
    context.cancellation.throwIfCancelled();
    require(sessionValid(context.sessionId) && command.size() <= 65536 && !ii::core::trim_ascii(command).empty() && !command.contains('\0')
        && description.size() <= 4096 && timeoutMs > 0 && timeoutMs <= d->options.maxRuntimeMs
        && !iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical().empty()
        && (iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical() == d->workspace||iiFileProvider::fsio::PathInfo(context.originalWorkingDirectory).canonical()==d->workspace), "Invalid shell execution request");
    auto job = std::make_shared<Impl::Job>();
    const auto id = "sh-" + iiLocalLLM::detail::requestId();
    {
        std::lock_guard guard(d->mutex); require(!d->closing, "Shell task manager is closed", ErrorCode::ShuttingDown);
        int running = 0;
        for (const auto& [key, existing] : d->jobs) {
            std::lock_guard item(existing->mutex); if (!existing->done) ++running;
            else if (existing->worker.joinable()) existing->worker.join();
        }
        require(running < d->options.maxConcurrent && d->jobs.size() < size_t(d->options.maxRecords), "Shell task capacity reached", ErrorCode::ResourceLimit);
        job->directory = iiFileProvider::fsio::PathInfo(d->directory).join(id);
        require(iiFileProvider::fsio::ensureDirectory(job->directory) && iiFileProvider::fsio::setMode(job->directory, privateDirectory), "Cannot create private shell task", ErrorCode::StorageFailure);
        iiFileProvider::native::Device output(false); const auto outputPathForIO=iiFileProvider::fsio::path(Impl::outputPath(*job));
        require(agent_files::openNew(output,outputPathForIO) && output.setPermissions(privateFile), "Cannot create shell output", ErrorCode::StorageFailure); output.close();
        const auto points = agent_text::points(command);
        const auto label = description.empty() ? agent_text::utf8(points.data(), std::min<std::size_t>(points.size(),1024)) : description;
        job->metadata = {{"schema", "iisacc.agent.shell/1"}, {"task_id", id}, {"task_type", "local_bash"}, {"session_id", context.sessionId},
            {"run_id", context.runId}, {"working_directory", iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical()}, {"command", command}, {"description", label},
            {"status", "pending"}, {"created_at", double(now())}, {"started_at", nullptr}, {"finished_at", nullptr},
            {"exitCode", nullptr}, {"output_bytes", 0}, {"timeout_ms", timeoutMs}, {"error_code", ""}, {"error", ""}};
        Impl::save(*job); d->jobs.emplace(id, job);
        try { job->worker = std::thread([impl = d.get(), job] { impl->execute(job); }); }
        catch (...) { job->ready = job->done = true; job->metadata["status"] = "failed"; job->metadata["error_code"] = "runtime_failure"; Impl::save(*job); throw; }
    }
    std::unique_lock guard(job->mutex);
    while (!job->ready) {
        if (context.cancellation.isCancelled()) job->cancel.cancel();
        job->changed.wait_for(guard, std::chrono::milliseconds(10));
    }
    if (context.cancellation.isCancelled()) {
        job->cancel.cancel(); while (!job->done) job->changed.wait_for(guard, std::chrono::milliseconds(10));
        context.cancellation.throwIfCancelled();
    }
    auto value = Impl::view(*job); value["backgroundTaskId"] = id; return value;
}
ii::json::Object ShellTasks::output(const std::string& session, const std::string& id, bool block, int timeoutMs, std::int64_t offset, int limit, const CancellationToken& token) const {
    require(timeoutMs >= 0 && timeoutMs <= 600000 && offset >= 0 && offset <= 64 * 1024 * 1024 && limit > 0 && limit <= 65536, "Invalid shell output limits");
    token.throwIfCancelled(); auto job = d->find(session, id); std::unique_lock guard(job->mutex);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (block && !job->done && std::chrono::steady_clock::now() < deadline) {
        token.throwIfCancelled(); job->changed.wait_for(guard, std::chrono::milliseconds(10));
    }
    token.throwIfCancelled(); auto task = Impl::view(*job); const auto path = Impl::outputPath(*job);
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path); require(!iiFileProvider::fsio::PathInfo(path).linked() && iiFileProvider::fsio::PathInfo(path).regular() && agent_files::openRead(file,filePathForIO) && file.seek(offset),
        "Cannot read shell output", ErrorCode::StorageFailure);
    const auto bytes = agent_files::read(file,limit); task["output"] = std::string(bytes);
    // Byte pages may split UTF-8, and shell output may be binary. Preserve exact
    // page bytes alongside the display string for lossless consumers.
    task["output_base64"] = std::string(ii::core::encode_base64(bytes)); task["offset"] = double(offset);
    task["next_offset"] = double(offset + bytes.size()); task["has_more"] = offset + bytes.size() < file.size();
    const auto status=job->done?"success":block?"timeout":"not_ready";
    guard.unlock();(void)d->find(session,id); // Recheck ownership after a blocking wait.
    return {{"retrieval_status",status},{"task",task}};
}
ii::json::Object ShellTasks::stop(const std::string& session, const std::string& id, const CancellationToken& token) {
    token.throwIfCancelled();std::unique_lock owner(d->mutex);auto job=d->findLocked(session,id);std::unique_lock guard(job->mutex);
    require(!job->done, "Shell task is not running"); job->cancel.cancel();
    owner.unlock();
    while (!job->done) { job->changed.wait_for(guard, std::chrono::milliseconds(10)); token.throwIfCancelled(); }
    return {{"task_id", id}, {"task_type", "local_bash"}, {"command", job->metadata["command"]}, {"status", job->metadata["status"]},
        {"message", "Shell task reached a terminal state after stop was requested"}};
}
ii::json::Array ShellTasks::list(const std::string& session, int offset, int limit) const {
    require(sessionValid(session) && offset >= 0 && offset <= 1000000 && limit > 0 && limit <= 100, "Invalid shell list request");
    std::vector<ii::json::Object> values;
    { std::lock_guard guard(d->mutex); for (const auto& [id, job] : d->jobs) {
        std::lock_guard item(job->mutex); if (d->owners->owner(id,job->metadata["session_id"].text()) != session) continue;
        auto value = Impl::view(*job); value.erase("command"); values.push_back(value);
    } }
    std::sort(values.begin(), values.end(), [](const auto& a, const auto& b) {
        if (active(a) != active(b)) return active(a);
        if (a["created_at"] != b["created_at"]) return a["created_at"].number() > b["created_at"].number();
        return a["task_id"].text() < b["task_id"].text();
    });
    ii::json::Array result; for (size_t n = size_t(offset); n < values.size() && result.size() < limit; ++n) result.push_back(values[n]); return result;
}
ii::json::Array ShellTasks::transferSession(const std::string& from,const std::string& to,const CancellationToken& token) {
    require(sessionValid(from)&&sessionValid(to)&&from!=to,"Invalid shell session transfer");token.throwIfCancelled();
    std::lock_guard lock(d->mutex);require(!d->closing,"Shell host is closing",ErrorCode::ShuttingDown);
    std::vector<std::string> ids;ii::json::Array result;
    for(const auto& [id,job]:d->jobs) {
        std::lock_guard item(job->mutex);
        if(d->owners->owner(id,job->metadata["session_id"].text())==from){ids.push_back(id);result.push_back(id);}
    }
    token.throwIfCancelled();d->owners->transfer(ids,to);return result;
}
bool ShellTasks::ownsOutput(const std::string& session, const std::string& path) const {
    const iiFileProvider::fsio::PathInfo parent(iiFileProvider::fsio::PathInfo(path).parent()); if (iiFileProvider::fsio::PathInfo(path).name() != "output.log" || !taskValid(parent.name())) return false;
    try { auto job = d->find(session, parent.name()); return path == Impl::outputPath(*job) && !iiFileProvider::fsio::PathInfo(path).linked(); }
    catch (const Error&) { return false; }
}
bool ShellTasks::containsStatePath(const std::string& path) const { return path == d->directory || path.starts_with(d->directory + '/'); }
void registerShellTaskControls(ToolRegistry& registry, std::shared_ptr<ShellTasks> tasks, bool deferred) {
    require(bool(tasks), "Shell task controls require a manager");
    const ii::json::Object id{{"type", "string"}, {"pattern", "^sh-[0-9a-f-]{36}$"}};
    Tool output; output.definition.name = "TaskOutput";
    output.definition.description = "Read a background shell's output and status. block=true waits up to timeout milliseconds; cancelling this wait does not stop the task. Use next_offset to read further bytes.";
    output.definition.inputSchema = schema({{"task_id", id}, {"block", ii::json::Object{{"type", "boolean"}}}, {"timeout", integer(0, 600000)},
        {"offset", integer(0, 64 * 1024 * 1024)}, {"limit_bytes", integer(1, 65536)}}, {"task_id"});
    output.definition.readOnly = true;
    output.definition.outputSchema = schema({{"retrieval_status", ii::json::Object{{"enum", ii::json::Array{"success", "timeout", "not_ready"}}}}, {"task", taskSchema(false)}}, {"retrieval_status", "task"});
    output.execute = [tasks](const ii::json::Object& args, const ToolContext& context) {
        return result(tasks->output(context.sessionId, args["task_id"].text(), args["block"].flag(true), args["timeout"].int32(30000),
            std::int64_t(args["offset"].number()), args["limit_bytes"].int32(24576), context.cancellation));
    };
    Tool stop; stop.definition.name = "TaskStop"; stop.definition.description = "Stop this session's running background shell and its process group. Completed tasks cannot be stopped.";
    stop.definition.inputSchema = schema({{"task_id", id}, {"shell_id", id}});
    stop.definition.inputSchema["oneOf"] = ii::json::Array{ii::json::Object{{"required", ii::json::Array{"task_id"}}}, ii::json::Object{{"required", ii::json::Array{"shell_id"}}}};
    stop.definition.outputSchema = schema({{"task_id", id}, {"task_type", ii::json::Object{{"const", "local_bash"}}},
        {"command", ii::json::Object{{"type", "string"}}}, {"status", ii::json::Object{{"enum", ii::json::Array{"completed", "failed", "killed"}}}},
        {"message", ii::json::Object{{"type", "string"}}}}, {"task_id", "task_type", "command", "status", "message"});
    stop.execute = [tasks](const ii::json::Object& args, const ToolContext& context) {
        return result(tasks->stop(context.sessionId, args.contains("task_id") ? args["task_id"].text() : args["shell_id"].text(), context.cancellation));
    };
    Tool list; list.definition.name = "ShellTaskList"; list.definition.description = "List this session's actual background shell executions, separate from the planning TaskList. Use offset/limit to page the history.";
    list.definition.inputSchema = schema({{"offset", integer(0, 1000000)}, {"limit", integer(1, 100)}}); list.definition.readOnly = true;
    list.definition.outputSchema = schema({{"tasks", ii::json::Object{{"type", "array"}, {"maxItems", 100}, {"items", taskSchema(false)}}},
        {"next_offset", integer(0, 1000100)}}, {"tasks"});
    list.execute = [tasks](const ii::json::Object& args, const ToolContext& context) {
        context.cancellation.throwIfCancelled(); const int offset = args["offset"].int32(), limit = args["limit"].int32(100);
        const auto values = tasks->list(context.sessionId, offset, limit); ii::json::Object data{{"tasks", values}};
        if (values.size() == limit) data["next_offset"] = offset + limit;
        return result(data);
    };
    list.transferSession=[tasks](const std::string& from,const std::string& to,const CancellationToken& token){return tasks->transferSession(from,to,token);};
    for (auto* tool : {&output, &stop, &list}) {
        tool->definition.deferred = deferred; tool->definition.concurrencySafe = true;
        tool->definition.metadata = {{"source", "builtin.shell.control"}, {"search_hint", "background shell task output logs stop running"}};
        registry.add(std::move(*tool));
    }
}
}
