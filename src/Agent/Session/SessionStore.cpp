#if defined(__unix__)||defined(__APPLE__)
#include <unistd.h>
#endif
#include <iiFileProviderPresentation.h>
#include <cctype>
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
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
#include <iiMultimodalAgent/agent/StorageCleanup.h>
#include <iiMultimodalAgent/agent/SessionStore.h>
#include <iiMultimodalAgent/agent/ProtocolState.h>
#include <iiMultimodalAgent/agent/Compaction.h>
#include <algorithm>

namespace iiMultimodalAgent::agent {
namespace {
void storage(bool condition, const std::string& message) { if (!condition) throw Error(ErrorCode::StorageFailure, message); }
std::string line(const ii::json::Object& o) { return ii::json::serialize(o) + '\n'; }
ii::json::Object object(const std::string& bytes) {
    auto doc = ii::json::read_document(bytes).value_or(ii::json::Item{});
    if (!doc.is_object()) throw Error(ErrorCode::ProtocolError, "Corrupt transcript JSON record");
    return doc.object();
}
std::string safeId(const std::string& id) {
    static const agent_text::Pattern uuid("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$");
    if (!uuid.search(id).matched()) throw Error(ErrorCode::InvalidArgument, "Invalid agent session ID");
    return id;
}
void plain(const std::string& path) {
    for(auto info=iiFileProvider::fsio::PathInfo(path);;info=iiFileProvider::fsio::PathInfo(info.parent())) {
        storage(!info.linked(),"Session artifact paths must not contain symlinks");
        if(info.absolute()==info.parent())break;
    }
}
void readableDirectory(const iiFileProvider::fsio::PathInfo& info) {
    storage(info.directory(),"Cannot enumerate session artifact directory");
#if defined(__unix__) || defined(__APPLE__)
    storage(::access(info.nativePath().c_str(),R_OK|X_OK)==0,"Cannot traverse session artifact directory");
#endif
}
ii::json::Item mapStrings(const ii::json::Item& value,const std::function<std::string(std::string)>& map) {
    if(value.is_text())return map(value.text());
    if(value.is_array()){ii::json::Array result;for(const auto& v:value.array())result.push_back(mapStrings(v,map));return result;}
    if(value.is_object()){ii::json::Object result;const auto object=value.object();for(auto it=object.begin();it!=object.end();++it)result[map(it->first)]=mapStrings(it->second,map);return result;}
    return value;
}
void cloneArtifacts(Session& value,const std::string& source,const std::string& destination,bool all) try {
    if(source.empty())return;
    const auto from=iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(source).absolute()).lexically_normal()),to=iiFileProvider::fsio::PathInfo(destination).join("artifacts");
    plain(from);if(!iiFileProvider::fsio::PathInfo(from).exists())return;readableDirectory(iiFileProvider::fsio::PathInfo(from));
    std::vector<std::string> references{value.systemPrompt};
    auto collect=[&](std::string text){references.push_back(text);return text;};
    for(const auto& message:value.messages)(void)mapStrings(toJson(message),collect);
    for(const auto& checkpoint:value.compactions)references.push_back(checkpoint.summary);
    int entries=0;std::int64_t total=0;
    agent_files::DirectoryWalk files(from,{.hidden=true},true);
    while(files.hasNext()) {
        const auto path=files.next();const auto info=files.current();const auto relative=iiFileProvider::fsio::PathInfo(from).relative(path);
        if(++entries>4096||std::ranges::count(relative,'/')>32)throw Error(ErrorCode::ResourceLimit,"Session artifact tree exceeds 4096 entries or 32 levels");
        plain(path);if(info.directory()){readableDirectory(info);continue;}storage(info.regular(),"Session artifact must be a regular file");
        if(!all&&!std::any_of(references.cbegin(),references.cend(),[&](const auto& s){
            std::size_t at=0;while((at=s.find(path,at))!=std::string::npos){at+=path.size();if(at==s.size())return true;
                const auto next=s[at];if(!std::isalnum(static_cast<unsigned char>(next))&&!std::string("/._-%~\\").contains(next))return true;}return false;
        }))continue;
        constexpr std::int64_t fileLimit=64*1024*1024,totalLimit=256*1024*1024;
        const auto originalSize=info.bytes();const auto mode=info.permissions();
        const auto stamp=iiFileProvider::native::Presentation::cacheChangeToken(info.nativePath());
        if(originalSize<0||originalSize>fileLimit||total>totalLimit-originalSize)throw Error(ErrorCode::ResourceLimit,"Session artifact copy exceeds 64 MiB per file or 256 MiB total");
        iiFileProvider::native::Device input(false); const auto inputPathForIO=iiFileProvider::fsio::path(path);storage(agent_files::openRead(input,inputPathForIO),"Cannot read session artifact");
        const auto bytes=agent_files::read(input,fileLimit+1);
        storage(!input.failed()&&bytes.size()==originalSize,"Session artifact changed while copying");
        plain(path);const iiFileProvider::fsio::PathInfo after(path);
        storage(after.regular()&&after.bytes()==originalSize&&after.permissions()==mode
            &&stamp==iiFileProvider::native::Presentation::cacheChangeToken(after.nativePath()),"Session artifact changed while copying");
        const auto target=iiFileProvider::fsio::PathInfo(to).join(relative);storage(iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(target).parent()),"Cannot create fork artifact directory");
        iiFileProvider::native::AtomicSave output; const auto outputPathForSave = iiFileProvider::fsio::path(target);storage(agent_files::stage(output,outputPathForSave)&&output.setPermissions(mode)
            &&agent_files::write(output.device(),bytes)==bytes.size()&&output.commit().succeeded,"Cannot copy session artifact");total+=bytes.size();
    }
    const auto remap=[&](std::string text){if(text==from)return to;agent_text::substitute(text,from+'/',to+'/');return text;};
    value.systemPrompt=remap(value.systemPrompt);
    for(auto& message:value.messages)message=messageFromJson(mapStrings(toJson(message),remap).object());
    for(auto& checkpoint:value.compactions)checkpoint.summary=remap(checkpoint.summary);
} catch(const std::filesystem::filesystem_error& e) {
    throw Error(ErrorCode::StorageFailure,e.what());
}
Session publish(const std::string& root, std::int64_t maximum, Session value,
    const std::function<void(Session&,const std::string&)>& initialize = {}) {
    if(!value.parentSessionId.empty()) {
        safeId(value.parentSessionId);
        if(value.parentSessionId==value.id)throw Error(ErrorCode::InvalidArgument,"A session cannot be its own parent");
    }
    const auto directory = iiFileProvider::fsio::PathInfo(root).join(value.id);
    storage(iiFileProvider::fsio::createDirectoryExclusive(directory), "Cannot create agent session directory");
    struct DirectoryGuard { std::string path; bool keep = false; ~DirectoryGuard() { if (!keep) detail::removeOwnedDirectory(path); } } guard{directory};
    if(initialize)initialize(value,directory);
    const auto header = line({{"type", "session"}, {"version", 2}, {"id", value.id}, {"model", value.model},
        {"system_prompt", value.systemPrompt}, {"working_directory", value.workingDirectory},{"parent_session_id",value.parentSessionId}});
    if (header.size() > 4 * 1024 * 1024 || header.size() > maximum)
        throw Error(ErrorCode::ResourceLimit, "Agent transcript header exceeds limit");
    iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(directory).join("transcript.jsonl"));
    storage(agent_files::stage(file,filePathForSave) && agent_files::write(file.device(),header) == header.size(), "Cannot create agent transcript");
    detail::ProtocolState state; std::string parent; std::int64_t size = header.size();
    Session prefix = value; prefix.messages.clear(); prefix.compactions.clear(); std::ptrdiff_t checkpoint = 0;
    for (const auto& message : value.messages) {
        state.accept(message);
        const auto bytes = line({{"type", "message"}, {"parent_id", parent}, {"message", toJson(message)}});
        if (bytes.size() > 4 * 1024 * 1024 || size > maximum - bytes.size())
            throw Error(ErrorCode::ResourceLimit, "Forked transcript exceeds limit");
        storage(agent_files::write(file.device(),bytes) == bytes.size(), "Cannot write forked transcript");
        size += bytes.size(); parent = message.id; prefix.messages.push_back(message);
        while (checkpoint < value.compactions.size() && value.compactions[checkpoint].atMessageId == message.id) {
            const auto& c = value.compactions[checkpoint++]; detail::validateCompaction(prefix, c);
            const auto record = line({{"type", "compaction"}, {"checkpoint", toJson(c)}});
            if (record.size() > 4 * 1024 * 1024 || size > maximum - record.size())
                throw Error(ErrorCode::ResourceLimit, "Forked compaction record exceeds limit");
            storage(agent_files::write(file.device(),record) == record.size(), "Cannot write forked compaction");
            size += record.size(); prefix.compactions.push_back(c);
        }
    }
    if (checkpoint != value.compactions.size()) throw Error(ErrorCode::ProtocolError, "Fork has an invalid compaction boundary");
    storage(file.commit().succeeded, "Cannot publish agent transcript"); guard.keep = true; return value;
}
}
class SessionLease::Impl {
public:
    Session value;
    std::string directory;
    std::unique_ptr<iiFileProvider::native::FileLease> lock;
    iiFileProvider::native::Device file{false};
    std::int64_t maximum = 0;
    detail::ProtocolState state;
    int version = 2;
};
SessionLease::SessionLease(std::unique_ptr<Impl> impl) : d(std::move(impl)) {}
SessionLease::~SessionLease() = default;
const Session& SessionLease::session() const { return d->value; }
void SessionLease::setExecutionDirectory(std::string path) {
    const auto root=iiFileProvider::fsio::PathInfo(path).canonical();
    if(root.empty()||!iiFileProvider::fsio::PathInfo(root).directory())throw Error(ErrorCode::InvalidArgument,"Execution workspace must exist");
    d->value.workingDirectory=root;
}
std::string SessionLease::artifactsDirectory() const { return iiFileProvider::fsio::PathInfo(d->directory).join("artifacts"); }
void SessionLease::compact(Compaction c) {
    detail::validateCompaction(d->value, c);
    const auto bytes = line({{"type", "compaction"}, {"checkpoint", toJson(c)}});
    if (bytes.size() > 4 * 1024 * 1024 || d->file.size() > d->maximum - std::int64_t(bytes.size()))
        throw Error(ErrorCode::ResourceLimit, "Compaction transcript size limit exceeded");
    if (d->version == 1) {
        storage(d->file.seek(0), "Cannot seek legacy transcript");
        auto header = object(agent_files::line(d->file,4*1024*1024+1)); header["version"] = 2;
        const auto remaining = agent_files::read(d->file,d->maximum);
        iiFileProvider::native::AtomicSave replacement; const auto replacementPathForSave = d->file.path();
        storage(agent_files::stage(replacement,replacementPathForSave), "Cannot migrate legacy transcript");
        const auto first = line(header);
        storage(agent_files::write(replacement.device(),first) == first.size() && agent_files::write(replacement.device(),remaining) == remaining.size(),
            "Cannot write migrated transcript");
        // Windows denies replacement while this lease still holds the old file.
        d->file.close();
        // This private transcript handle does not schedule preview reads.
        if (!replacement.commit().succeeded) {
            (void)agent_files::openTranscript(d->file,replacementPathForSave);
            throw Error(ErrorCode::StorageFailure, "Cannot atomically migrate legacy transcript");
        }
        storage(agent_files::openTranscript(d->file,replacementPathForSave), "Cannot reopen migrated transcript"); d->version = 2;
    }
    storage(d->file.seek(d->file.size()), "Cannot seek compaction transcript");
    const auto originalSize = d->file.size();
    if (!agent_files::appendRecord(d->file,bytes)) {
        (void)d->file.resize(originalSize);
        throw Error(ErrorCode::StorageFailure, "Cannot append compaction checkpoint");
    }
    d->value.compactions.push_back(std::move(c));
}
void SessionLease::append(Message message) {
    if (message.id.empty()) message.id = iiLocalLLM::detail::requestId();
    d->state.check(message);
    if (message.id.starts_with("iilocal.compaction:")) throw Error(ErrorCode::InvalidArgument, "Message ID uses the reserved compaction prefix");
    const auto parent = d->value.messages.empty() ? std::string() : d->value.messages.back().id;
    const auto bytes = line({{"type", "message"}, {"parent_id", parent}, {"message", toJson(message)}});
    if (bytes.size() > 4 * 1024 * 1024 || d->file.size() > d->maximum - std::int64_t(bytes.size()))
        throw Error(ErrorCode::ResourceLimit, "Agent transcript size limit exceeded");
    storage(d->file.seek(d->file.size()), "Cannot seek agent transcript");
    const auto originalSize = d->file.size();
    if (!agent_files::appendRecord(d->file,bytes)) {
        (void)d->file.resize(originalSize);
        throw Error(ErrorCode::StorageFailure, "Cannot append agent transcript");
    }
    d->state.accept(message);
    d->value.messages.push_back(std::move(message));
}
SessionStore::SessionStore(std::string directory, std::int64_t maximum) : maxTranscriptBytes_(maximum) {
    if (ii::core::trim_ascii(directory).empty() || maximum < 1024) throw Error(ErrorCode::InvalidArgument, "Invalid agent transcript store");
    storage(iiFileProvider::fsio::ensureDirectory(directory), "Cannot create agent sessions directory");
    directory_ = iiFileProvider::fsio::PathInfo(directory).canonical();
    storage(!directory_.empty(), "Cannot resolve agent sessions directory");
}
Session SessionStore::create(std::string model, std::string prompt, std::string workingDirectory) const {
    const auto workspace = iiFileProvider::fsio::PathInfo(workingDirectory).canonical();
    if (ii::core::trim_ascii(model).empty() || workspace.empty() || !iiFileProvider::fsio::PathInfo(workspace).directory())
        throw Error(ErrorCode::InvalidArgument, "Model and existing workspace are required");
    Session value{iiLocalLLM::detail::requestId(), std::move(model), std::move(prompt), workspace, {}};
    return publish(directory_, maxTranscriptBytes_, std::move(value));
}
Session SessionStore::fork(const std::string& id, const std::string& throughMessageId,const std::function<void(const Session&)>& beforePublish) const {
    const auto source = acquire(id); auto value = source->session();
    if (!throughMessageId.empty()) {
        std::ptrdiff_t end = 0;
        while (end < value.messages.size() && value.messages[end].id != throughMessageId) ++end;
        if (end == value.messages.size()) throw Error(ErrorCode::NotFound, "Fork message was not found");
        value.messages.resize(end+1);
        std::set<std::string> kept; for (const auto& message : value.messages) kept.insert(message.id);
        std::erase_if(value.compactions, [&](const Compaction& c) { return !kept.contains(c.atMessageId); });
    }
    if (!pendingToolCalls(value.messages).empty())
        throw Error(ErrorCode::InvalidArgument, "Cannot fork across an unresolved tool call");
    value.parentSessionId=id;value.id = iiLocalLLM::detail::requestId();
    return publish(directory_, maxTranscriptBytes_, std::move(value),[&](Session& target,const std::string& directory){
        cloneArtifacts(target,source->artifactsDirectory(),directory,throughMessageId.empty());
        if(beforePublish)beforePublish(target);
    });
}
Session SessionStore::createFromSnapshot(Session value,const std::function<void(const std::string&, std::vector<Message>&)>& initialize,const std::string& artifacts) const {
    const auto workspace = iiFileProvider::fsio::PathInfo(value.workingDirectory).canonical();
    if (ii::core::trim_ascii(value.model).empty() || workspace.empty() || !iiFileProvider::fsio::PathInfo(workspace).directory()
        || !pendingToolCalls(value.messages).empty())
        throw Error(ErrorCode::InvalidArgument, "Invalid or unresolved child session snapshot");
    value.workingDirectory = workspace;
    if(!value.id.empty())value.parentSessionId=value.id;
    value.id = iiLocalLLM::detail::requestId();
    if(initialize) initialize(value.id,value.messages);
    if(!pendingToolCalls(value.messages).empty()) throw Error(ErrorCode::InvalidArgument,"Unresolved initialized child snapshot");
    return publish(directory_, maxTranscriptBytes_, std::move(value),[&](Session& target,const std::string& directory){cloneArtifacts(target,artifacts,directory,false);});
}
std::unique_ptr<SessionLease> SessionStore::acquire(const std::string& id) const {
    const auto directory = iiFileProvider::fsio::PathInfo(directory_).join(safeId(id));
    const iiFileProvider::fsio::PathInfo info(directory);
    if (!info.directory()) throw Error(ErrorCode::NotFound, "Agent session not found");
    storage(!info.linked() && info.canonical() == directory, "Agent session directory must not be a symlink");
    auto d = std::make_unique<SessionLease::Impl>(); d->directory = directory; d->maximum = maxTranscriptBytes_;
    d->lock = std::make_unique<iiFileProvider::native::FileLease>(iiFileProvider::fsio::PathInfo(directory).join("session.lock"));
    if (!d->lock->acquire()) throw Error(ErrorCode::ModelInUse, "Agent session is already in use");
    const auto path = iiFileProvider::fsio::PathInfo(directory).join("transcript.jsonl");
    storage(!iiFileProvider::fsio::PathInfo(path).linked(), "Transcript must not be a symlink");
    storage(agent_files::openTranscript(d->file,iiFileProvider::fsio::path(path)),"Cannot open agent transcript");
    if (d->file.size() > maxTranscriptBytes_) throw Error(ErrorCode::ResourceLimit, "Agent transcript exceeds configured limit");
    const auto headerLine = agent_files::line(d->file,4 * 1024 * 1024 + 1);
    if (!headerLine.ends_with('\n')) throw Error(ErrorCode::ProtocolError, "Missing complete transcript header");
    const auto header = object(headerLine);
    if (header["type"] != "session" || (header["version"] != 1 && header["version"] != 2) || header["id"] != id
        || !header["model"].is_text() || header["model"].text().empty()
        || !header["system_prompt"].is_text() || !header["working_directory"].is_text())
        throw Error(ErrorCode::ProtocolError, "Invalid agent transcript header");
    d->version = header["version"].int32();
    d->value = {id, header["model"].text(), header["system_prompt"].text(), header["working_directory"].text(), {}};
    if(header.contains("parent_session_id")) {
        if(!header["parent_session_id"].is_text()||header["parent_session_id"]==id)throw Error(ErrorCode::ProtocolError,"Invalid session parent");
        d->value.parentSessionId=header["parent_session_id"].text();if(!d->value.parentSessionId.empty())safeId(d->value.parentSessionId);
    }
    while (!(d->file.pos()==d->file.size())) {
        const auto start = d->file.pos();
        const auto bytes = agent_files::line(d->file,4 * 1024 * 1024 + 1);
        if (!bytes.ends_with('\n')) {
            if (!(d->file.pos()==d->file.size())) throw Error(ErrorCode::ResourceLimit, "Agent transcript record exceeds 4 MiB");
            storage(d->file.resize(start), "Cannot discard interrupted transcript tail");
            break;
        }
        if (bytes.size() > 4 * 1024 * 1024) throw Error(ErrorCode::ResourceLimit, "Agent transcript record exceeds 4 MiB");
        const auto record = object(bytes);
        if (d->version == 2 && record["type"] == "compaction") {
            if (!record["checkpoint"].is_object()) throw Error(ErrorCode::ProtocolError, "Missing compaction checkpoint");
            auto c = compactionFromJson(record["checkpoint"].object());
            detail::validateCompaction(d->value, c); d->value.compactions.push_back(std::move(c)); continue;
        }
        const auto expectedParent = d->value.messages.empty() ? std::string() : d->value.messages.back().id;
        if (record["type"] != "message" || !record["message"].is_object() || record["parent_id"] != expectedParent)
            throw Error(ErrorCode::ProtocolError, "Invalid transcript chain");
        auto message = messageFromJson(record["message"].object());
        if (message.id.starts_with("iilocal.compaction:")) throw Error(ErrorCode::ProtocolError, "Reserved transcript message ID");
        d->state.accept(message); d->value.messages.push_back(std::move(message));
    }
    return std::unique_ptr<SessionLease>(new SessionLease(std::move(d)));
}
Session SessionStore::load(const std::string& id) const { return acquire(id)->session(); }
Session SessionStore::metadata(const std::string& id) const {
    const auto directory = iiFileProvider::fsio::PathInfo(directory_).join(safeId(id)); const iiFileProvider::fsio::PathInfo info(directory);
    if (!info.directory()) throw Error(ErrorCode::NotFound, "Agent session not found");
    storage(!info.linked() && info.canonical() == directory, "Agent session directory must not be a symlink");
    const auto path = iiFileProvider::fsio::PathInfo(directory).join("transcript.jsonl"); const iiFileProvider::fsio::PathInfo transcript(path);
    storage(!transcript.linked() && transcript.regular(), "Transcript must be a regular file");
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path); storage(agent_files::openRead(file,filePathForIO), "Cannot read agent session metadata");
    const auto bytes = agent_files::line(file,4 * 1024 * 1024 + 1);
    if (!bytes.ends_with('\n') || bytes.size() > 4 * 1024 * 1024) throw Error(ErrorCode::ProtocolError, "Missing complete transcript header");
    const auto h = object(bytes);
    if (h["type"] != "session" || (h["version"] != 1 && h["version"] != 2) || h["id"] != id || !h["model"].is_text()
        || h["model"].text().empty() || !h["system_prompt"].is_text() || !h["working_directory"].is_text())
        throw Error(ErrorCode::ProtocolError, "Invalid agent transcript header");
    Session result{id, h["model"].text(), h["system_prompt"].text(), h["working_directory"].text(), {}};
    if(h.contains("parent_session_id")) {
        if(!h["parent_session_id"].is_text()||h["parent_session_id"]==id)throw Error(ErrorCode::ProtocolError,"Invalid session parent");
        result.parentSessionId=h["parent_session_id"].text();if(!result.parentSessionId.empty())safeId(result.parentSessionId);
    }
    return result;
}
std::vector<std::string> SessionStore::list() const {
    std::vector<std::string> result;
    for (const auto& name : iiFileProvider::fsio::PathInfo(directory_).names({.kind=iiFileProvider::fsio::Listing::Kind::directories})) {
        try { safeId(name); if (iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(directory_).join(name + "/transcript.jsonl")).exists()) result.push_back(name); }
        catch (const Error&) {}
    }
    return result;
}
}
