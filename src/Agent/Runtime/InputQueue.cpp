#include <format>
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <cstdint>
#include <filesystem>
#include <AgentFiles.h>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/InputQueue.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <iiMultimodalAgent/Inference.h>
#include <algorithm>
#include <chrono>
#include <cmath>

namespace iiMultimodalAgent::agent {
namespace {
constexpr std::int64_t maximum = 9007199254740991LL;
const auto filePermissions = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
const auto directoryPermissions = filePermissions | std::filesystem::perms::owner_exec;
void require(bool ok, const std::string& text, ErrorCode code = ErrorCode::InvalidArgument) { if (!ok) throw Error(code, text); }
#ifdef _WIN32
bool transientSharingError(DWORD error) {
    return error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION
        || error == ERROR_LOCK_VIOLATION || error == ERROR_DELETE_PENDING;
}
#endif
bool validId(const std::string& id) {
    static const agent_text::Pattern pattern("\\A[A-Za-z0-9][A-Za-z0-9_.-]{0,127}\\z");
    return pattern.search(id).matched();
}
int priority(const ii::json::Object& input) {
    const auto p = input["priority"].text(); return p == "now" ? 0 : p == "next" ? 1 : 2;
}
ii::json::Object normalized(ii::json::Object input, const InputQueueOptions& o) {
    const std::set<std::string> allowed{"text", "priority", "kind", "context_paths", "content"};
    for (auto it = input.begin(); it != input.end(); ++it) require(allowed.contains(it->first), "Unknown queued input field: " + it->first);
    if(!input.contains("text")&&input.contains("content"))input["text"]="";
    if(input.contains("content")) {
        require(input["content"].is_array(),"Queued content must be an array");
        (void)nativeContent(input["content"].array(),o.maxBytes);
    }
    require(input["text"].is_text() && (!ii::core::trim_ascii(input["text"].text()).empty() || !input["content"].array().empty())
        && input["text"].text().size() <= o.maxTextCharacters, "Invalid queued input text");
    if (!input.contains("kind")) input["kind"] = "prompt";
    require(input["kind"] == "prompt" || input["kind"] == "notification", "Invalid queued input kind");
    if (!input.contains("priority")) input["priority"] = input["kind"] == "notification" ? "later" : "next";
    require(input["priority"] == "now" || input["priority"] == "next" || input["priority"] == "later", "Invalid queued input priority");
    if (!input.contains("context_paths")) input["context_paths"] = ii::json::Array{};
    require(input["context_paths"].is_array() && input["context_paths"].array().size() <= 128, "Invalid queued context paths");
    for (const auto& p : input["context_paths"].array())
        require(p.is_text() && !p.text().empty() && p.text().size() <= 4096, "Invalid queued context path");
    return input;
}
struct State {
    std::int64_t revision = 0, nextSequence = 1;
    std::vector<ii::json::Object> inputs;
    std::vector<ii::json::Object> ordered() const {
        auto sorted = inputs;
        std::stable_sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return priority(a) < priority(b); });
        return sorted;
    }
};
class LockedState {
public:
    std::string path, session;
    iiFileProvider::native::FileLease lock;
    InputQueueOptions options;
    static std::string sessionPath(const std::string& root, const std::string& id) {
        require(validId(id), "Invalid input queue session ID"); const auto path = iiFileProvider::fsio::PathInfo(root).join(id);
        require(!iiFileProvider::fsio::PathInfo(path).linked() && iiFileProvider::fsio::ensureDirectory(path) && iiFileProvider::fsio::PathInfo(path).canonical() == path
            && iiFileProvider::fsio::setMode(path, directoryPermissions), "Cannot open private input queue", ErrorCode::StorageFailure);
        require(!iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(path).join("queue.lock")).linked(), "Input queue lock is a symlink", ErrorCode::StorageFailure);
        return path;
    }
    LockedState(const std::string& root, const std::string& id, InputQueueOptions o, const CancellationToken& token,
        const std::string& lockName = "queue.lock")
        : path(sessionPath(root, id)), session(id), lock(iiFileProvider::fsio::PathInfo(path).join(lockName)), options(o) {
        require(!iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(path).join(lockName)).linked(),"Input queue lock is a symlink",ErrorCode::StorageFailure);
        token.throwIfCancelled(); const auto start = std::chrono::steady_clock::now();
        while (!lock.acquire()) {
            token.throwIfCancelled();
#ifdef _WIN32
            const auto nativeError = GetLastError();
            const auto message = std::format("Cannot lock input queue (Win32 {})",nativeError);
            const iiFileProvider::fsio::PathInfo parent(path);
            const bool disappeared = nativeError == ERROR_FILE_NOT_FOUND && parent.directory()
                && !parent.linked() && parent.canonical() == path;
            const bool pendingDelete = disappeared
                || (lock.failure() == iiFileProvider::native::FileCode::IoFailure && transientSharingError(nativeError));
#else
            const auto message = std::string("Cannot lock input queue");
            const bool pendingDelete = false;
#endif
            const bool contended = lock.failure() == iiFileProvider::native::FileCode::Conflict;
            require(contended || pendingDelete, message, ErrorCode::StorageFailure);
            if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(o.lockTimeoutMs))
                throw Error(contended ? ErrorCode::Timeout : ErrorCode::StorageFailure,
                            contended ? std::string("Input queue lock timed out") : message);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        token.throwIfCancelled();
    }
    State read() const {
        State state; const auto name = iiFileProvider::fsio::PathInfo(path).join("queue.json"); const iiFileProvider::fsio::PathInfo info(name);
        require(!info.linked(), "Input queue is a symlink", ErrorCode::StorageFailure);
        if (!info.exists()) return state;
        require(info.regular(), "Input queue is not a regular file", ErrorCode::StorageFailure);
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(name); require(agent_files::openRead(file,filePathForIO), "Cannot read input queue", ErrorCode::StorageFailure);
        const auto bytes = agent_files::read(file,options.maxBytes + 1);
        require(bytes.size() <= options.maxBytes && (file.pos()==file.size()), "Input queue byte limit exceeded", ErrorCode::ResourceLimit);
        const auto doc = ii::json::read_document(bytes).value_or(ii::json::Item{}); const auto data = doc.object();
        require(doc.is_object() && data.size() == 5
            && data["schema"] == "iisacc.agent.inputs/1" && data["session_id"] == session && data["inputs"].is_array(),
            "Corrupt input queue", ErrorCode::ProtocolError);
        auto number = [&](const char* key, std::int64_t minimum) {
            const auto v = data[key]; require(v.is_number() && v.number() >= minimum && v.number() <= maximum
                && v.number() == std::floor(v.number()), "Corrupt queue sequence", ErrorCode::ProtocolError); return std::int64_t(v.number());
        };
        state.revision = number("revision", 0); state.nextSequence = number("next_sequence", 1);
        // schema, session_id, revision, next_sequence, inputs
        require(data["inputs"].array().size() <= options.maxPending, "Input queue capacity exceeded", ErrorCode::ResourceLimit);
        std::set<std::string> ids; std::int64_t previous = 0;
        for (const auto& v : data["inputs"].array()) {
            auto item = v.object(); const auto id = agent_text::extract(item,"id"); const auto seq = agent_text::extract(item,"sequence");
            require(v.is_object() && validId(id.text()) && id.is_text() && !ids.contains(id.text()) && seq.is_number()
                && seq.number() > previous && seq.number() < state.nextSequence && seq.number() == std::floor(seq.number()),
                "Corrupt queued input identity", ErrorCode::ProtocolError);
            try { require(normalized(item, options) == item, "Incomplete queued input"); }
            catch (const Error&) { throw Error(ErrorCode::ProtocolError, "Corrupt queued input fields"); }
            previous = std::int64_t(seq.number()); ids.insert(id.text()); state.inputs.push_back(v.object());
        }
        return state;
    }
    void write(State& state, const CancellationToken& token) const {
        require(state.revision < maximum && state.nextSequence <= maximum, "Input queue sequence exhausted", ErrorCode::ResourceLimit);
        ii::json::Array items; for (const auto& input : state.inputs) items.push_back(input);
        const ii::json::Object data{{"schema", "iisacc.agent.inputs/1"}, {"session_id", session}, {"revision", double(state.revision + 1)},
            {"next_sequence", double(state.nextSequence)}, {"inputs", items}};
        const auto bytes = ii::json::serialize(data) + '\n';
        require(bytes.size() <= options.maxBytes, "Input queue byte limit exceeded", ErrorCode::ResourceLimit);
        const auto started = std::chrono::steady_clock::now();
        for (;;) {
            token.throwIfCancelled();
            iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(path).join("queue.json")); 
            require(!iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::text(filePathForSave)).linked(), "Input queue is a symlink", ErrorCode::StorageFailure);
            require(agent_files::stage(file,filePathForSave) && file.setPermissions(filePermissions) && agent_files::write(file.device(),bytes) == bytes.size(),
                "Cannot write input queue", ErrorCode::StorageFailure);
            token.throwIfCancelled();
            const auto publication=file.commit();const bool committed=publication.succeeded;
#ifdef _WIN32
            const auto nativeError = GetLastError();
#else
            (void)started;
#endif
            if (committed) { ++state.revision; return; }
#ifdef _WIN32
            // Windows can reject replacement while another producer's short
            // lived reader or preview handle is closing. Keep queue.lock and
            // retry a fresh atomic save; never fall back to in-place writing.
            if (transientSharingError(nativeError)
                && std::chrono::steady_clock::now() - started < std::chrono::milliseconds(options.lockTimeoutMs)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            throw Error(ErrorCode::StorageFailure,
                        std::format("Cannot publish input queue (Win32 {}): ",nativeError) + publication.message);
#else
            throw Error(ErrorCode::StorageFailure, "Cannot publish input queue: " + publication.message);
#endif
        }
    }
};
}
InputQueue::InputQueue(std::string directory, InputQueueOptions options) : options_(options) {
    require(!ii::core::trim_ascii(directory).empty() && options.maxPending >= 1 && options.maxPending <= 10000
        && options.maxTextCharacters >= 1 && options.maxTextCharacters <= 1048576 && options.maxBytes >= 1024
        && options.maxBytes <= 64 * 1024 * 1024 && options.lockTimeoutMs >= 1 && options.lockTimeoutMs <= 60000, "Invalid input queue configuration");
    require(iiFileProvider::fsio::ensureDirectory(directory), "Cannot create input queue root", ErrorCode::StorageFailure);
    directory_ = iiFileProvider::fsio::PathInfo(directory).canonical();
    require(!directory_.empty() && iiFileProvider::fsio::setMode(directory_, directoryPermissions), "Cannot protect input queue root", ErrorCode::StorageFailure);
}
ii::json::Object InputQueue::enqueue(const std::string& id, const ii::json::Object& input, const CancellationToken& token) const {
    return enqueueIdentified(id,iiLocalLLM::detail::requestId(),input,token);
}
ii::json::Object InputQueue::enqueueIdentified(const std::string& id,const std::string& inputId,const ii::json::Object& input,const CancellationToken& token)const {
    require(validId(inputId),"Invalid producer input identity");
    token.throwIfCancelled(); auto item = normalized(input, options_); LockedState file(directory_, id, options_, token); auto state = file.read();
    for(const auto& existing:state.inputs)if(existing["id"]==inputId) {
        auto payload=existing;payload.erase("id");payload.erase("sequence");
        require(payload==item,"Producer input identity has a conflicting payload",ErrorCode::AlreadyExists);
        return {{"input",existing},{"revision",double(state.revision)}};
    }
    require(state.inputs.size() < options_.maxPending, "Input queue is full", ErrorCode::QueueFull);
    require(state.nextSequence < maximum, "Input queue sequence exhausted", ErrorCode::ResourceLimit);
    item["id"] = inputId; item["sequence"] = double(state.nextSequence++);
    state.inputs.push_back(item); file.write(state, token); return {{"input", item}, {"revision", double(state.revision)}};
}
ii::json::Object InputQueue::snapshot(const std::string& id, int offset, int limit, const CancellationToken& token) const {
    require(offset >= 0 && limit >= 1 && limit <= 1000, "Invalid input queue page"); LockedState file(directory_, id, options_, token);
    const auto state = file.read(); const auto ordered = state.ordered(); ii::json::Array items;
    for (std::ptrdiff_t n = offset; n < ordered.size() && items.size() < limit; ++n) items.push_back(ordered[n]);
    ii::json::Object result{{"revision", double(state.revision)}, {"count", ordered.size()}, {"inputs", items}};
    if (std::ptrdiff_t(offset) + items.size() < ordered.size()) result["next_offset"] = offset + items.size();
    return result;
}
ii::json::Object InputQueue::remove(const std::string& id, const std::string& inputId, const CancellationToken& token) const {
    require(validId(inputId), "Invalid queued input ID"); LockedState file(directory_, id, options_, token); auto state = file.read();
    const auto old = state.inputs.size(); std::erase_if(state.inputs,[&](const auto& input) { return input["id"] == inputId; });
    require(state.inputs.size() != old, "Queued input was not found", ErrorCode::NotFound); file.write(state, token);
    return {{"removed", true}, {"input_id", inputId}, {"revision", double(state.revision)}};
}
int InputQueue::deliver(const std::string& id, bool includeLater, int limit,
    const std::function<void(const ii::json::Object&)>& persist, const CancellationToken& token) const {
    require(bool(persist),"Invalid input delivery callback");
    return deliver(id,includeLater,limit,[](const ii::json::Object&){return ii::json::Object{};},
        [&](const ii::json::Object& input,const ii::json::Object&){persist(input);return true;},token);
}
int InputQueue::transferNotifications(const std::string& from,const std::string& to,const std::vector<std::string>& inputIds,const CancellationToken& token,std::vector<std::string>* pendingAtDestination) const {
    require(validId(from)&&validId(to)&&inputIds.size()<=10000,"Invalid notification transfer");
    std::set<std::string> ids;for(const auto& id:inputIds){require(validId(id),"Invalid notification identity");ids.insert(id);}
    if(pendingAtDestination)pendingAtDestination->clear();
    if(ids.empty())return 0;
    if(from==to) {
        LockedState queue(directory_,from,options_,token);
        for(const auto& input:queue.read().inputs)if(ids.contains(input["id"].text())) {
            require(input["kind"]=="notification","Only notification identities can be queried");
            if(pendingAtDestination)pendingAtDestination->push_back(input["id"].text());
        }
        return 0;
    }
    const auto first=std::min(from,to),second=std::max(from,to);
    LockedState firstDelivery(directory_,first,options_,token,"delivery.lock"),secondDelivery(directory_,second,options_,token,"delivery.lock");
    LockedState firstQueue(directory_,first,options_,token),secondQueue(directory_,second,options_,token);
    auto& source=from==first?firstQueue:secondQueue;auto& destination=to==first?firstQueue:secondQueue;
    auto previous=source.read(),next=destination.read();int moved=0;bool inserted=false;
    auto identity=[](ii::json::Object value){value.erase("sequence");return value;};
    for(auto input:previous.inputs)if(ids.contains(input["id"].text())) {
        require(input["kind"]=="notification","Only notifications can follow a session clear");
        const auto present=std::find_if(next.inputs.begin(),next.inputs.end(),[&](const auto& item){return item["id"]==input["id"];});
        if(present!=next.inputs.end())require(identity(*present)==identity(input),"Conflicting notification transfer",ErrorCode::ProtocolError);
        else {
            require(next.inputs.size()<options_.maxPending,"Destination input queue is full",ErrorCode::QueueFull);
            require(next.nextSequence<maximum,"Input queue sequence exhausted",ErrorCode::ResourceLimit);
            input["sequence"]=double(next.nextSequence++);next.inputs.push_back(input);inserted=true;
        }
        ++moved;
    }
    if(pendingAtDestination)for(const auto& input:next.inputs)if(ids.contains(input["id"].text())) {
        require(input["kind"]=="notification","Transferred identity is not a notification",ErrorCode::ProtocolError);
        pendingAtDestination->push_back(input["id"].text());
    }
    if(!moved)return 0;
    token.throwIfCancelled();if(inserted)destination.write(next,token);
    std::erase_if(previous.inputs, [&](const auto& input){return ids.contains(input["id"].text());});
    source.write(previous,{});return moved;
}
int InputQueue::deliver(const std::string& id,bool includeLater,int limit,
    const std::function<ii::json::Object(const ii::json::Object&)>& prepare,
    const std::function<bool(const ii::json::Object&,const ii::json::Object&)>& persist,const CancellationToken& token) const {
    require(bool(prepare)&&bool(persist)&&limit>=1&&limit<=256,"Invalid input delivery request");
    LockedState delivery(directory_,id,options_,token,"delivery.lock");
    std::vector<ii::json::Object> selected;
    {LockedState file(directory_,id,options_,token);selected=file.read().ordered();}
    int delivered=0,attempted=0;std::string kind;
    for(const auto& input:selected) {
        if ((!includeLater && priority(input) == 2) || attempted == limit) break;
        if (kind.empty()) kind = input["kind"].text();
        if (input["kind"] != kind) continue;
        ++attempted;token.throwIfCancelled();const auto prepared=prepare(input);token.throwIfCancelled();
        LockedState file(directory_,id,options_,token);auto state=file.read();
        const auto current=std::find_if(state.inputs.begin(),state.inputs.end(),[&](const auto& item){return item["id"]==input["id"];});
        if(current==state.inputs.end())continue;
        require(*current==input,"Queued input changed during preparation",ErrorCode::ProtocolError);
        token.throwIfCancelled();const auto proceed=persist(input,prepared);
        std::erase_if(state.inputs,[&](const auto& item) { return item["id"] == input["id"]; });
        // After persistence the acknowledgement is not cancelled midway; a failed
        // write leaves the durable input pending for ID-based transcript recovery.
        file.write(state, {}); ++delivered;
        if(!proceed)break;
    }
    return delivered;
}
}
