#include <format>
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <vector>
#include <map>
#include <set>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <AgentFiles.h>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/TaskStore.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <algorithm>
#include <chrono>
#include <cmath>

namespace iiMultimodalAgent::agent {
namespace {
constexpr std::int64_t maxInteger = 9007199254740991LL;
const auto ownerFile = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
const auto ownerDirectory = ownerFile | std::filesystem::perms::owner_exec;
void require(bool ok, const std::string& text, ErrorCode code = ErrorCode::InvalidArgument) {
    if (!ok) throw Error(code, text);
}
#ifdef _WIN32
bool transientSharingError(DWORD error) {
    return error==ERROR_ACCESS_DENIED || error==ERROR_SHARING_VIOLATION
        || error==ERROR_LOCK_VIOLATION || error==ERROR_DELETE_PENDING;
}
#endif
ii::json::Object stringSchema(int maximum, int minimum = 0) {
    return {{"type", "string"}, {"minLength", minimum}, {"maxLength", maximum}};
}
ii::json::Object integerSchema(int minimum, int maximum) { return {{"type", "integer"}, {"minimum", minimum}, {"maximum", maximum}}; }
ii::json::Object schema(ii::json::Object properties, ii::json::Array required = {}) {
    return {{"type", "object"}, {"properties", properties}, {"required", required}, {"additionalProperties", false}};
}
const ii::json::Object& todoSchema() {
    static const auto value = schema({{"content", stringSchema(4096, 1)}, {"activeForm", stringSchema(1024, 1)},
        {"status", ii::json::Object{{"type", "string"}, {"enum", ii::json::Array{"pending", "in_progress", "completed"}}}}},
        {"content", "activeForm", "status"});
    return value;
}
ii::json::Object todosSchema() { return {{"type", "array"}, {"maxItems", 1000}, {"items", todoSchema()}}; }
ii::json::Object revisionSchema() { return {{"type", "integer"}, {"minimum", 0}, {"maximum", double(maxInteger)}}; }
ii::json::Object metadataSchema() { return {{"type", "object"}, {"maxProperties", 256}}; }
bool validId(const std::string& id) {
    static const agent_text::Pattern pattern("\\A[A-Za-z0-9][A-Za-z0-9_.-]{0,127}\\z");
    return pattern.search(id).matched();
}
bool validTaskId(const std::string& id) {
    static const agent_text::Pattern pattern("\\A[1-9][0-9]{0,15}\\z");
    return pattern.search(id).matched() && agent_text::decimal<std::int64_t>(id) <= maxInteger;
}
bool validStatus(const ii::json::Item& status) { return status == "pending" || status == "in_progress" || status == "completed"; }
std::int64_t integer(const ii::json::Item& v) {
    require(v.is_number() && v.number() >= 0 && v.number() <= double(maxInteger)
        && v.number() == std::floor(v.number()), "Corrupt task integer", ErrorCode::ProtocolError);
    return std::int64_t(v.number());
}
ii::json::Array unresolved(const ii::json::Object& task, const std::map<std::string, ii::json::Object>& tasks) {
    ii::json::Array out;
    for (const auto& id : task["blockedBy"].array()) if (tasks.at(id.text())["status"] != "completed") out.push_back(id);
    return out;
}
ii::json::Object taskView(ii::json::Object task, const std::map<std::string, ii::json::Object>& tasks) {
    task["unresolvedBlockedBy"] = unresolved(task, tasks); return task;
}
ii::json::Array sorted(const std::map<std::string, ii::json::Object>& tasks) {
    auto keys = agent_text::keys(tasks); std::sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) { return agent_text::decimal<std::int64_t>(a) < agent_text::decimal<std::int64_t>(b); });
    ii::json::Array out; for (const auto& id : keys) out.push_back(tasks.at(id)); return out;
}
void validateGraph(const std::map<std::string, ii::json::Object>& tasks, ErrorCode code) {
    std::map<std::string, int> incoming;
    for (auto it = tasks.begin(); it != tasks.end(); ++it) {
        incoming[it->first] = it->second["blockedBy"].array().size();
        for (const auto* field : {"blocks", "blockedBy"}) {
            std::set<std::string> seen;
            for (const auto& v : it->second[field].array()) {
                const auto id = v.text();
                require(v.is_text() && id != it->first && tasks.contains(id) && !seen.contains(id), "Invalid task dependency", code);
                seen.insert(id);
                const auto reverse = std::string(field) == "blocks" ? "blockedBy" : "blocks";
                require(std::ranges::contains(tasks.at(id)[reverse].array(),it->first), "Inconsistent task dependency", code);
            }
        }
    }
    std::vector<std::string> ready; for (auto it = incoming.begin(); it != incoming.end(); ++it) if (!it->second) ready.push_back(it->first);
    std::ptrdiff_t visited = 0;
    while (!ready.empty()) {
        const auto id=ready.back();ready.pop_back(); ++visited;
        for (const auto& child : tasks.at(id)["blocks"].array()) if (--incoming[child.text()] == 0) ready.push_back(child.text());
    }
    require(visited == tasks.size(), "Task dependency cycle", code);
}
const ToolRegistry& validators() {
    static const auto registry = [] {
        auto r = std::make_unique<ToolRegistry>();
        for (auto d : taskToolDefinitions()) {
            Tool t; t.definition = std::move(d); t.execute = [](const auto&, const auto&) { return ToolResult{}; }; r->add(std::move(t));
        }
        return r;
    }();
    return *registry;
}
struct Board {
    std::string listId;
    std::int64_t revision = 0, nextId = 1;
    std::map<std::string, ii::json::Object> tasks;
    ii::json::Array todos;
    ii::json::Object json() const { return {{"schema", "iisacc.agent.tasks/1"}, {"listId", listId}, {"revision", double(revision)},
        {"nextId", double(nextId)}, {"tasks", sorted(tasks)}, {"todos", todos}}; }
};
std::string listDirectory(const std::string& root, const std::string& list) {
    require(validId(list), "Invalid task list ID");
    const auto path = iiFileProvider::fsio::PathInfo(root).join(list);
    require(!iiFileProvider::fsio::PathInfo(path).linked(), "Task list must not be a symlink", ErrorCode::StorageFailure);
    require(iiFileProvider::fsio::ensureDirectory(path) && iiFileProvider::fsio::PathInfo(path).canonical() == path
        && iiFileProvider::fsio::setMode(path, ownerDirectory), "Cannot open private task list", ErrorCode::StorageFailure);
    return path;
}
class LockedBoard {
public:
    std::string path;
    iiFileProvider::native::FileLease lock;
    LockedBoard(const std::string& root, const std::string& list, const TaskStoreOptions& o, const CancellationToken& token)
        : path(listDirectory(root, list)), lock(iiFileProvider::fsio::PathInfo(path).join("board.lock")) {
        token.throwIfCancelled();
        require(!iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(path).join("board.lock")).linked(), "Task lock must not be a symlink", ErrorCode::StorageFailure);
        const auto start = std::chrono::steady_clock::now();
        while (!lock.acquire()) {
            token.throwIfCancelled();
#ifdef _WIN32
            const auto nativeError=GetLastError();
            const auto message=std::format("Cannot lock task list (Win32 {})",nativeError);
            const iiFileProvider::fsio::PathInfo parent(path);
            const bool disappeared=nativeError==ERROR_FILE_NOT_FOUND && parent.directory()
                && !parent.linked() && parent.canonical()==path;
            const bool pendingDelete=disappeared || (lock.failure()==iiFileProvider::native::FileCode::IoFailure
                && transientSharingError(nativeError));
#else
            const auto message=std::string("Cannot lock task list");
            const bool pendingDelete=false;
#endif
            const bool contended=lock.failure()==iiFileProvider::native::FileCode::Conflict;
            require(contended || pendingDelete,message,ErrorCode::StorageFailure);
            if(std::chrono::steady_clock::now()-start>=std::chrono::milliseconds(o.lockTimeoutMs))
                throw Error(contended?ErrorCode::Timeout:ErrorCode::StorageFailure,
                    contended?std::string("Task list lock timed out"):message);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        token.throwIfCancelled();
    }
    Board read(const std::string& list, const TaskStoreOptions& options) {
        const iiFileProvider::fsio::PathInfo retired(iiFileProvider::fsio::PathInfo(path).join("retired.json"));
        require(!retired.linked(),"Task retirement marker is a symlink",ErrorCode::StorageFailure);
        require(!retired.exists(),"Task list has been retired",ErrorCode::NotFound);
        Board b; b.listId = list; const auto filePath = iiFileProvider::fsio::PathInfo(path).join("board.json"); const iiFileProvider::fsio::PathInfo info(filePath);
        require(!info.linked(), "Task state must not be a symlink", ErrorCode::StorageFailure);
        if (!info.exists()) return b;
        require(info.regular(), "Task state is not a regular file", ErrorCode::StorageFailure);
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(filePath); require(agent_files::openRead(file,filePathForIO), "Cannot read task state", ErrorCode::StorageFailure);
        const auto bytes = agent_files::read(file,options.maxBytes + 1);
        require(bytes.size() <= options.maxBytes && (file.pos()==file.size()), "Task state exceeds limit", ErrorCode::ResourceLimit);
        const auto doc = ii::json::read_document(bytes).value_or(ii::json::Item{}); const auto o = doc.object();
        require(doc.is_object() && o.size() == 6 && o["schema"] == "iisacc.agent.tasks/1"
            && o["listId"] == list && o["tasks"].is_array() && o["todos"].is_array(), "Corrupt task state", ErrorCode::ProtocolError);
        b.revision = integer(o["revision"]); b.nextId = integer(o["nextId"]);
        require(b.nextId >= 1 && o["tasks"].array().size() <= options.maxTasks && o["todos"].array().size() <= options.maxTodos,
            "Task state exceeds configured capacity", ErrorCode::ResourceLimit);
        for (const auto& v : o["tasks"].array()) {
            const auto t = v.object(); const auto id = t["id"].text();
            require(v.is_object() && t.size() == 9 && validTaskId(id) && agent_text::decimal<std::int64_t>(id) < b.nextId && !b.tasks.contains(id)
                && validStatus(t["status"]) && t["blocks"].is_array() && t["blockedBy"].is_array()
                && t["owner"].is_text() && t["activeForm"].is_text()
                && t["metadata"].is_object(), "Corrupt task record", ErrorCode::ProtocolError);
            try {
                validators().validateInput("TaskCreate", {{"subject", t["subject"]}, {"description", t["description"]},
                    {"activeForm", t["activeForm"]}, {"metadata", t["metadata"]}});
                validators().validateInput("TaskUpdate", {{"taskId", id}, {"owner", t["owner"]}});
            }
            catch (const Error&) { throw Error(ErrorCode::ProtocolError, "Corrupt task fields"); }
            require(!ii::core::trim_ascii(t["subject"].text()).empty() && ii::json::serialize(t["metadata"].object()).size() <= 65536,
                "Corrupt task metadata or subject", ErrorCode::ProtocolError);
            b.tasks.insert_or_assign(id,t);
        }
        b.todos = o["todos"].array();
        try { validators().validateInput("TodoWrite", {{"todos", b.todos}}); }
        catch (const Error&) { throw Error(ErrorCode::ProtocolError, "Corrupt todo list"); }
        validateGraph(b.tasks, ErrorCode::ProtocolError); return b;
    }
    void write(const Board& board, const TaskStoreOptions& options, const CancellationToken& token) {
        const auto bytes = ii::json::serialize(board.json()) + '\n';
        require(bytes.size() <= options.maxBytes, "Task state exceeds byte limit", ErrorCode::ResourceLimit);
        const auto started=std::chrono::steady_clock::now();
        for(;;) {
            token.throwIfCancelled();
            iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(path).join("board.json")); 
            require(!iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::text(filePathForSave)).linked(), "Task state must not be a symlink", ErrorCode::StorageFailure);
            require(agent_files::stage(file,filePathForSave) && file.setPermissions(ownerFile) && agent_files::write(file.device(),bytes) == bytes.size(),
                "Cannot write task state", ErrorCode::StorageFailure);
            token.throwIfCancelled();
            const auto publication=file.commit();const bool committed=publication.succeeded;
#ifdef _WIN32
            const auto nativeError=GetLastError();
#else
            (void)started;
#endif
            if(committed)return;
#ifdef _WIN32
            // Keep board.lock and the previous JSON while a peer's closing
            // reader temporarily denies atomic replacement. Never overwrite it.
            if(transientSharingError(nativeError)
                && std::chrono::steady_clock::now()-started<std::chrono::milliseconds(options.lockTimeoutMs)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5)); continue;
            }
            throw Error(ErrorCode::StorageFailure,
                std::format("Cannot publish task state (Win32 {}): ",nativeError)+publication.message);
#else
            throw Error(ErrorCode::StorageFailure,"Cannot publish task state: "+publication.message);
#endif
        }
    }
};
ToolResult result(ii::json::Object data) {
    return {std::string(ii::json::serialize(data)), std::move(data)};
}
}
std::vector<ToolDefinition> taskToolDefinitions(bool deferred) {
    const auto id = ii::json::Object{{"type", "string"}, {"pattern", "^[1-9][0-9]{0,15}$"}};
    const auto ids = ii::json::Object{{"type", "array"}, {"maxItems", 1000}, {"uniqueItems", true}, {"items", id}};
    const auto status = ii::json::Object{{"type", "string"}, {"enum", ii::json::Array{"pending", "in_progress", "completed", "deleted"}}};
    const auto page = ii::json::Object{{"offset", integerSchema(0, 1000000)}, {"limit", integerSchema(1, 100)}};
    std::vector<ToolDefinition> definitions;
    auto add = [&](std::string name, std::string description, ii::json::Object input, bool readOnly = false) {
        ToolDefinition d; d.name = std::move(name); d.description = std::move(description); d.inputSchema = std::move(input);
        d.readOnly = readOnly; d.concurrencySafe = true; d.deferred = deferred;
        d.metadata = {{"source", "builtin.task"}, {"search_hint", "tasks todo plan checklist dependencies owner"}};
        definitions.push_back(std::move(d));
    };
    add("TaskCreate", "Create a persistent task with a pending status. Task state tracks work; it does not execute the work.",
        schema({{"subject", stringSchema(1024, 1)}, {"description", stringSchema(65536)}, {"activeForm", stringSchema(1024)},
            {"metadata", metadataSchema()}, {"expectedRevision", revisionSchema()}}, {"subject", "description"}));
    add("TaskGet", "Read a task, its owner and all dependency links, including unresolved blockers.", schema({{"taskId", id}}, {"taskId"}), true);
    add("TaskList", "List tasks in numeric ID order. blockedBy contains unresolved blockers. Follow nextOffset for more tasks.", schema(page), true);
    add("TaskUpdate", "Update task fields, merge metadata (null removes a key), add or remove dependency links, or delete a task. "
        "A completion status is a recorded claim; verify the work before marking it completed.",
        schema({{"taskId", id}, {"subject", stringSchema(1024, 1)}, {"description", stringSchema(65536)}, {"activeForm", stringSchema(1024)},
            {"status", status}, {"owner", stringSchema(128)}, {"metadata", metadataSchema()}, {"expectedRevision", revisionSchema()},
            {"addBlocks", ids}, {"addBlockedBy", ids}, {"removeBlocks", ids}, {"removeBlockedBy", ids}}, {"taskId"}));
    add("TaskClaim", "Atomically claim an unfinished, unblocked task and mark it in_progress. Refuses another owner; optionally refuses when the owner has another open task.",
        schema({{"taskId", id}, {"owner", stringSchema(128, 1)}, {"checkOwnerBusy", ii::json::Object{{"type", "boolean"}}},
            {"expectedRevision", revisionSchema()}}, {"taskId", "owner"}));
    add("TodoWrite", "Replace this session's entire checklist. Completed entries remain until explicitly removed. This records progress without performing the work.",
        schema({{"todos", todosSchema()}, {"expectedRevision", revisionSchema()}}, {"todos"}));
    add("TodoRead", "Read this session's current checklist. Follow nextOffset for more entries.", schema(page), true);
    const auto regularStatus = ii::json::Object{{"type", "string"}, {"enum", ii::json::Array{"pending", "in_progress", "completed"}}};
    const auto summaryFields = ii::json::Object{{"id", id}, {"subject", stringSchema(1024, 1)}, {"status", regularStatus},
        {"owner", stringSchema(128)}, {"blockedBy", ids}};
    auto taskFields = summaryFields;
    taskFields["description"] = stringSchema(65536); taskFields["activeForm"] = stringSchema(1024);
    taskFields["metadata"] = metadataSchema(); taskFields["blocks"] = ids; taskFields["unresolvedBlockedBy"] = ids;
    ii::json::Array taskRequired; for (auto it = taskFields.begin(); it != taskFields.end(); ++it) taskRequired.push_back(it->first);
    const auto task = schema(taskFields, taskRequired);
    for (auto& d : definitions) {
        ii::json::Object fields{{"revision", revisionSchema()}}; ii::json::Array required{"revision"};
        if (d.name == "TaskCreate" || d.name == "TaskGet" || d.name == "TaskClaim") {
            fields["task"] = task; required.push_back("task");
            if (d.name == "TaskClaim") {
                fields["success"] = ii::json::Object{{"type", "boolean"}}; required.push_back("success");
                fields["reason"] = ii::json::Object{{"type", "string"}, {"enum", ii::json::Array{"already_claimed", "completed", "blocked", "owner_busy"}}};
            }
        } else if (d.name == "TaskUpdate") {
            d.outputSchema = {{"oneOf", ii::json::Array{
                schema({{"revision", revisionSchema()}, {"task", task}}, {"revision", "task"}),
                schema({{"revision", revisionSchema()}, {"deleted", ii::json::Object{{"const", true}}}, {"taskId", id}}, {"revision", "deleted", "taskId"})}}};
            continue;
        } else if (d.name == "TodoWrite") {
            fields["oldTodos"] = todosSchema(); fields["newTodos"] = todosSchema(); required.push_back("oldTodos"); required.push_back("newTodos");
        } else {
            const auto name = d.name == "TaskList" ? "tasks" : "todos";
            const auto item = d.name == "TaskList" ? schema(summaryFields, {"id", "subject", "status", "owner", "blockedBy"}) : todoSchema();
            fields[name] = ii::json::Object{{"type", "array"}, {"maxItems", 100}, {"items", item}}; required.push_back(name);
            fields["total"] = integerSchema(0, 1000); required.push_back("total"); fields["nextOffset"] = integerSchema(0, 1000);
        }
        d.outputSchema = schema(fields, required);
    }
    return definitions;
}
TaskStore::TaskStore(std::string directory, TaskStoreOptions options) : options_(options) {
    require(!ii::core::trim_ascii(directory).empty() && options.maxTasks > 0 && options.maxTasks <= 1000 && options.maxTodos > 0 && options.maxTodos <= 1000
        && options.maxBytes >= 1024 && options.maxBytes <= 64 * 1024 * 1024 && options.lockTimeoutMs > 0 && options.lockTimeoutMs <= 60000,
        "Invalid task store configuration");
    require(!iiFileProvider::fsio::PathInfo(directory).linked() && iiFileProvider::fsio::ensureDirectory(directory), "Cannot create task store", ErrorCode::StorageFailure);
    directory_ = iiFileProvider::fsio::PathInfo(directory).canonical();
    require(!directory_.empty() && iiFileProvider::fsio::setMode(directory_, ownerDirectory), "Cannot make task store private", ErrorCode::StorageFailure);
}
ii::json::Object TaskStore::snapshot(const std::string& listId, const CancellationToken& token) const {
    token.throwIfCancelled(); LockedBoard locked(directory_, listId, options_, token);
    return locked.read(listId, options_).json();
}
ToolResult TaskStore::execute(const std::string& listId, const std::string& operation, const ii::json::Object& args,
    const CancellationToken& token, const TaskCommitCallback& beforeCommit) const {
    token.throwIfCancelled(); validators().validateInput(operation, args);
    LockedBoard locked(directory_, listId, options_, token); auto b = locked.read(listId, options_);
    const auto original = b.json();
    if (args.contains("expectedRevision")) require(integer(args["expectedRevision"]) == b.revision,
        "Task list revision changed; read the current state before retrying", ErrorCode::AlreadyExists);
    ii::json::Object data{{"revision", double(b.revision)}};
    TaskChange change{listId, operation};
    const auto id = args["taskId"].text();
    if (operation == "TaskCreate") {
        require(!ii::core::trim_ascii(args["subject"].text()).empty(), "Task subject must not be blank");
        require(b.tasks.size() < options_.maxTasks && b.nextId < maxInteger, "Task capacity reached", ErrorCode::ResourceLimit);
        ii::json::Object t{{"id", std::to_string(b.nextId++)}, {"subject", args["subject"]}, {"description", args["description"]},
            {"activeForm", args["activeForm"].text()}, {"status", "pending"}, {"owner", ""},
            {"metadata", args["metadata"].object()}, {"blocks", ii::json::Array{}}, {"blockedBy", ii::json::Array{}}};
        require(ii::json::serialize(t["metadata"].object()).size() <= 65536, "Task metadata exceeds 64 KiB", ErrorCode::ResourceLimit);
        b.tasks[t["id"].text()] = t; change.after = t; data["task"] = taskView(t, b.tasks);
    } else if (operation == "TaskGet") {
        require(b.tasks.contains(id), "Task not found", ErrorCode::NotFound); data["task"] = taskView(b.tasks[id], b.tasks);
    } else if (operation == "TaskList" || operation == "TodoRead") {
        const bool todos = operation == "TodoRead"; const auto values = todos ? b.todos : sorted(b.tasks);
        const int offset = args["offset"].int32(), limit = args["limit"].int32(100); ii::json::Array page;
        for (auto n = std::ptrdiff_t(offset); n < std::min<std::ptrdiff_t>(values.size(), std::ptrdiff_t(offset) + limit); ++n) {
            if (todos) { page.push_back(values[n]); continue; }
            const auto t = values[n].object();
            page.push_back(ii::json::Object{{"id", t["id"]}, {"subject", t["subject"]}, {"status", t["status"]},
                {"owner", t["owner"]}, {"blockedBy", unresolved(t, b.tasks)}});
        }
        data[todos ? "todos" : "tasks"] = page; data["total"] = values.size();
        if (std::ptrdiff_t(offset) + limit < values.size()) data["nextOffset"] = offset + limit;
    } else if (operation == "TodoWrite") {
        require(args["todos"].array().size() <= options_.maxTodos, "Todo capacity reached", ErrorCode::ResourceLimit);
        change.before = {{"todos", b.todos}}; data["oldTodos"] = b.todos; b.todos = args["todos"].array();
        change.after = {{"todos", b.todos}}; data["newTodos"] = b.todos;
    } else {
        require(b.tasks.contains(id), "Task not found", ErrorCode::NotFound);
        auto t = b.tasks[id]; change.before = t;
        if (operation == "TaskClaim") {
            const auto owner = args["owner"].text(); require(!ii::core::trim_ascii(owner).empty(), "Task owner must not be blank");
            std::string reason;
            if (!t["owner"].text().empty() && t["owner"] != owner) reason = "already_claimed";
            else if (t["status"] == "completed") reason = "completed";
            else if (!unresolved(t, b.tasks).empty()) reason = "blocked";
            else if (args["checkOwnerBusy"].flag()) {
                for (auto it = b.tasks.begin(); it != b.tasks.end(); ++it)
                    if (it->first != id && it->second["owner"] == owner && it->second["status"] != "completed") { reason = "owner_busy"; break; }
            }
            data["success"] = reason.empty();
            if (!reason.empty()) { data["reason"] = reason; data["task"] = taskView(t, b.tasks); return result(data); }
            t["owner"] = owner; t["status"] = "in_progress"; b.tasks[id] = t; change.after = t; data["task"] = taskView(t, b.tasks);
        } else if (args["status"] == "deleted") {
            for (auto it = args.begin(); it != args.end(); ++it)
                require(it->first == "taskId" || it->first == "status" || it->first == "expectedRevision", "Deletion cannot include other updates");
            b.tasks.erase(id);
            for (auto it = b.tasks.begin(); it != b.tasks.end(); ++it) for (const auto* field : {"blocks", "blockedBy"}) {
                auto values = it->second[field].array(); for (auto n = values.size(); n-- > 0;) if (values[n] == id) values.erase(values.begin()+(n));
                it->second[field] = values;
            }
            data["deleted"] = true; data["taskId"] = id;
        } else {
            if (args.contains("subject")) require(!ii::core::trim_ascii(args["subject"].text()).empty(), "Task subject must not be blank");
            for (const auto* field : {"subject", "description", "activeForm", "status", "owner"}) if (args.contains(field)) t[field] = args[field];
            auto metadata = t["metadata"].object(); const auto changes = args["metadata"].object();
            for (auto it = changes.begin(); it != changes.end(); ++it) { if (it->second.null()) metadata.erase(it->first); else metadata[it->first] = it->second; }
            require(metadata.size() <= 256 && ii::json::serialize(metadata).size() <= 65536,
                "Task metadata exceeds limit", ErrorCode::ResourceLimit);
            t["metadata"] = metadata; b.tasks[id] = t;
            auto edge = [&](const std::string& from, const std::string& to, bool add) {
                require(from != to && b.tasks.contains(from) && b.tasks.contains(to), "Task dependency endpoint is missing or self-referencing");
                auto update = [&](const std::string& key, const char* field, const std::string& value) {
                    auto values = b.tasks[key][field].array();
                    if (add && !std::ranges::contains(values, value)) values.push_back(value);
                    if (!add) for (auto n = values.size(); n-- > 0;) if (values[n] == value) values.erase(values.begin()+(n));
                    b.tasks[key][field] = values;
                };
                update(from, "blocks", to); update(to, "blockedBy", from);
            };
            for (const auto* field : {"removeBlocks", "removeBlockedBy", "addBlocks", "addBlockedBy"}) {
                const auto key = std::string(field); const bool add = key.starts_with("add"), reverse = key.ends_with("BlockedBy");
                for (const auto& other : args[field].array()) edge(reverse ? other.text() : id, reverse ? id : other.text(), add);
            }
            validateGraph(b.tasks, ErrorCode::InvalidArgument); change.after = b.tasks[id]; data["task"] = taskView(b.tasks[id], b.tasks);
        }
    }
    if (b.json() != original) {
        require(b.revision < maxInteger, "Task revision capacity reached", ErrorCode::ResourceLimit);
        ++b.revision;
        require(ii::json::serialize(b.json()).size() + 1 <= options_.maxBytes, "Task state exceeds byte limit", ErrorCode::ResourceLimit);
        token.throwIfCancelled();
        if(beforeCommit) {
            // Verification may inspect or change this board. Never hold its
            // lock across host/model/tool callbacks or overwrite their changes.
            locked.lock.release();beforeCommit(change,token);token.throwIfCancelled();
            LockedBoard current(directory_,listId,options_,token);
            require(current.read(listId,options_).json()==original,
                "Task list changed during verification; read the current state before retrying",ErrorCode::AlreadyExists);
            current.write(b,options_,token);
        } else locked.write(b,options_,token);
        data["revision"] = double(b.revision);
    }
    return result(data);
}
void TaskStore::retire(const std::string& list,const CancellationToken& token)const {
    require(validId(list),"Invalid task list identity");LockedBoard locked(directory_,list,options_,token);
    const auto marker=iiFileProvider::fsio::PathInfo(locked.path).join("retired.json");
    require(!iiFileProvider::fsio::PathInfo(marker).linked(),"Task retirement marker is a symlink",ErrorCode::StorageFailure);
    iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(marker);const auto bytes=ii::json::serialize(ii::json::Object{{"schema","iisacc.agent.retired-tasks/1"},{"list_id",list}});
    require(agent_files::stage(file,filePathForSave)&&file.setPermissions(ownerFile)&&agent_files::write(file.device(),bytes)==bytes.size()&&file.commit().succeeded,"Cannot retire task namespace",ErrorCode::StorageFailure);
    const auto board=iiFileProvider::fsio::PathInfo(locked.path).join("board.json");
    require(!iiFileProvider::fsio::PathInfo(board).exists()||iiFileProvider::fsio::removeFile(board),"Task namespace retired but contents could not be removed",ErrorCode::StorageFailure);
}
std::vector<Tool> taskTools(std::shared_ptr<TaskStore> store, std::string listId, bool deferred, TaskCommitCallback callback) {
    require(bool(store) && (listId.empty() || validId(listId)), "Task tools require a store and valid host-selected list ID");
    std::vector<Tool> out;
    for (auto definition : taskToolDefinitions(deferred)) {
        Tool tool; tool.definition = definition;
        tool.execute = [store, listId, callback, name = definition.name](const ii::json::Object& args, const ToolContext& context) {
            return store->execute(listId.empty() ? context.sessionId : listId, name, args, context.cancellation, callback);
        };
        out.push_back(std::move(tool));
    }
    return out;
}
}
