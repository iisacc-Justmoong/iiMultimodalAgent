#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Time/Utc.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <AgentFiles.h>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/FileCheckpoints.h>
#include <iiMultimodalAgent/agent/StorageCleanup.h>
#include <algorithm>

namespace iiMultimodalAgent::agent {
namespace {
constexpr std::int64_t fileLimit=1024*1024, stateLimit=16*1024*1024, blobLimit=64*1024*1024;
constexpr int snapshotLimit=100, trackedLimit=256;
void check(bool ok,const std::string& text,ErrorCode code=ErrorCode::StorageFailure){if(!ok)throw Error(code,text);}
std::string hash(const std::string& bytes){return std::string(iiFileProvider::native::sha256(bytes));}
std::string uuid(){return iiLocalLLM::detail::requestId();}
bool inside(const std::string& path,const std::string& root){return !root.empty()&&(path==root||path.starts_with(root.ends_with('/')?root:root+'/'));}
bool digest(const std::string& value){static const agent_text::Pattern re("^[0-9a-f]{64}$");return re.search(value).matched();}
void validId(const std::string& value){check(ii::core::is_uuid(value)&&ii::core::ascii_lower(value)==value,"Invalid checkpoint/session ID",ErrorCode::InvalidArgument);}
void plainPath(const std::string& path){
    auto info=iiFileProvider::fsio::PathInfo(path);
    for(;;){check(!info.linked(),"Checkpoint paths must not contain symlinks: "+path);const auto parent=info.parent();if(parent==info.absolute())break;info=iiFileProvider::fsio::PathInfo(parent);}
}
std::string read(const std::string& path,std::int64_t limit){
    plainPath(path);check(iiFileProvider::fsio::PathInfo(path).regular(),"Checkpoint target is not a regular file: "+path);
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);check(agent_files::openRead(file,filePathForIO),"Cannot read checkpoint file: "+path);
    const auto bytes=agent_files::read(file,limit+1);check(!file.failed(),"Cannot read complete checkpoint file: "+path);
    check(bytes.size()<=limit,"Checkpoint file exceeds byte limit",ErrorCode::ResourceLimit);return bytes;
}
void write(const std::string& path,const std::string& bytes,std::optional<std::filesystem::perms> permissions={}){
    plainPath(path);iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(path);check(agent_files::stage(file,filePathForSave),"Cannot open checkpoint destination: "+path);
    if(permissions)check(file.setPermissions(*permissions),"Cannot restore file permissions");
    check(agent_files::write(file.device(),bytes)==bytes.size()&&file.commit().succeeded,"Cannot commit checkpoint file: "+path);
}
std::string scope(const ToolContext& c){return hash((c.workingDirectory+'\n'+std::to_string(c.workspaceRevision)));}
void target(const std::string& path,const ToolContext& c,const std::string& privateRoot){
    check(iiFileProvider::fsio::path(path).is_absolute()&&path.size()<=4096&&iiFileProvider::fsio::text(iiFileProvider::fsio::path(path).lexically_normal())==path&&!path.contains('\0'),"Invalid checkpoint target",ErrorCode::ProtocolError);
    plainPath(path);
    auto covered=[&](const std::string& root){return path!=root&&inside(path,root);};
    check(covered(c.workingDirectory)||std::any_of(c.workingDirectories.cbegin(),c.workingDirectories.cend(),covered),"Checkpoint target is outside current working directories",ErrorCode::Unauthorized);
    check(!inside(path,privateRoot)&&!inside(path,c.artifactsDirectory)&&!inside(path,c.plansDirectory),"Checkpoint target is host-private",ErrorCode::Unauthorized);
    for(const auto& denied:c.protectedPaths)check(!inside(path,denied)&&!inside(path,iiFileProvider::fsio::PathInfo(denied).canonical()),"Checkpoint target is protected",ErrorCode::Unauthorized);
    check(!iiFileProvider::fsio::PathInfo(path).exists()||iiFileProvider::fsio::PathInfo(path).regular(),"Checkpoint target is not a regular file: "+path);
}
ii::json::Object current(const std::string& path){
    plainPath(path);if(!iiFileProvider::fsio::PathInfo(path).exists())return {{"exists",false}};
    const auto bytes=read(path,fileLimit);return {{"exists",true},{"sha256",hash(bytes)},{"bytes",bytes.size()},{"permissions",int(iiFileProvider::fsio::PathInfo(path).permissions())}};
}
void validateBackup(const ii::json::Item& value){
    check(value.is_object(),"Invalid checkpoint backup",ErrorCode::ProtocolError);const auto o=value.object();
    check(o["exists"].is_boolean(),"Invalid checkpoint existence",ErrorCode::ProtocolError);
    if(!o["exists"].flag()){check(o.size()==1,"Invalid absent checkpoint",ErrorCode::ProtocolError);return;}
    check(o.size()==4&&digest(o["sha256"].text())&&o["bytes"].is_number()&&o["bytes"].number()==o["bytes"].integer()
        &&o["bytes"].integer()>=0&&o["bytes"].integer()<=fileLimit&&o["permissions"].is_number()
        &&o["permissions"].number()==o["permissions"].integer()&&o["permissions"].integer()>=0&&o["permissions"].integer()<=65535,"Invalid checkpoint backup fields",ErrorCode::ProtocolError);
}
struct Journal {
    std::string root,dir;iiFileProvider::native::FileLease lock;ii::json::Object state;
    Journal(const std::string& root,const ToolContext& c):root(root),dir(iiFileProvider::fsio::PathInfo(root).join(c.sessionId)),lock(dir+"/history.lock"){
        check(!c.workingDirectory.empty()&&iiFileProvider::fsio::PathInfo(c.workingDirectory).canonical()==c.workingDirectory&&iiFileProvider::fsio::PathInfo(c.workingDirectory).directory(),"Checkpoint workspace must be canonical",ErrorCode::InvalidArgument);
        c.cancellation.throwIfCancelled();validId(c.sessionId);plainPath(dir);check(iiFileProvider::fsio::ensureDirectory(dir),"Cannot create checkpoint directory");
        check(lock.acquire(),"File checkpoints are in use",ErrorCode::ModelInUse);
        const auto path=dir+"/state.json";plainPath(path);
        if(!iiFileProvider::fsio::PathInfo(path).exists())state={{"version",1},{"session_id",c.sessionId},{"sequence",0},{"snapshots",ii::json::Array{}},{"scopes",ii::json::Object{}}};
        else {
            const auto doc=ii::json::read_document(read(path,stateLimit)).value_or(ii::json::Item{});
            check(doc.is_object(),"Corrupt file checkpoint journal",ErrorCode::ProtocolError);state=doc.object();
        }
        validate(c);
    }
    void validate(const ToolContext& c){
        check(state["version"]==1&&state["session_id"]==c.sessionId&&state["sequence"].is_number()&&state["sequence"].number()==state["sequence"].integer()
            &&state["sequence"].integer()>=0&&state["sequence"].integer()<9007199254740991LL
            &&state["snapshots"].is_array()&&state["scopes"].is_object(),"Invalid file checkpoint journal",ErrorCode::ProtocolError);
        const auto scopes=state["scopes"].object();const auto snaps=state["snapshots"].array();
        check(snaps.size()<=snapshotLimit&&scopes.size()<=snapshotLimit,"Checkpoint history exceeds limits",ErrorCode::ResourceLimit);
        int tracked=0;
        for(auto it=scopes.begin();it!=scopes.end();++it){
            const auto o=it->second.object();const auto workspace=o["workspace"].text(),revision=o["revision"].text();bool ok=false;const auto n=agent_text::decimal<std::uint64_t>(revision,&ok);
            check(it->second.is_object()&&iiFileProvider::fsio::path(workspace).is_absolute()&&iiFileProvider::fsio::text(iiFileProvider::fsio::path(workspace).lexically_normal())==workspace&&ok&&std::to_string(n)==revision
                &&it->first==hash((workspace+'\n'+revision))&&o["initial"].is_object(),"Invalid checkpoint workspace",ErrorCode::ProtocolError);
            const auto files=o["initial"].object();tracked+=files.size();for(auto f=files.begin();f!=files.end();++f){check(iiFileProvider::fsio::path(f->first).is_absolute()&&iiFileProvider::fsio::text(iiFileProvider::fsio::path(f->first).lexically_normal())==f->first,"Invalid tracked path",ErrorCode::ProtocolError);validateBackup(f->second);}
        }
        check(tracked<=trackedLimit,"Too many tracked files",ErrorCode::ResourceLimit);std::set<std::string> seen;
        for(const auto& value:snaps){const auto o=value.object();validId(o["message_id"].text());const auto key=o["scope"].text();
            check(value.is_object()&&scopes.contains(key)&&o["files"].is_object()&&o["timestamp"].is_text(),"Invalid file checkpoint",ErrorCode::ProtocolError);
            const auto id=key+o["message_id"].text();check(!seen.contains(id),"Duplicate file checkpoint",ErrorCode::ProtocolError);seen.insert(id);
            const auto files=o["files"].object(),initial=scopes[key].object()["initial"].object();
            for(auto f=files.begin();f!=files.end();++f){check(initial.contains(f->first),"Untracked checkpoint file",ErrorCode::ProtocolError);validateBackup(f->second);}
        }
    }
    ii::json::Object capture(const std::string& path,const ToolContext& c){
        target(path,c,root);const auto result=current(path);if(!result["exists"].flag())return result;
        const auto bytes=read(path,fileLimit);check(hash(bytes)==result["sha256"].text(),"File changed while checkpointing");
        const auto blob=dir+'/'+result["sha256"].text()+".blob";
        if(iiFileProvider::fsio::PathInfo(blob).exists())check(read(blob,fileLimit)==bytes,"Corrupt existing checkpoint blob",ErrorCode::ProtocolError);
        else {std::int64_t total=0;for(const auto& info:iiFileProvider::fsio::PathInfo(dir).children({.suffix=".blob", .kind=iiFileProvider::fsio::Listing::Kind::files, .hidden=true}))total+=info.bytes();
            check(total<=blobLimit-bytes.size(),"Checkpoint blob storage exceeds 64 MiB",ErrorCode::ResourceLimit);write(blob,bytes);}
        return result;
    }
    int find(const std::string& id,const std::string& key)const{
        const auto snaps=state["snapshots"].array();for(int i=snaps.size()-1;i>=0;--i){const auto o=snaps[i].object();if(o["message_id"]==id&&o["scope"]==key)return i;}return -1;
    }
    ii::json::Object add(const std::string& id,const ToolContext& c){
        validId(id);const auto key=scope(c);const int found=find(id,key);if(found>=0)return state["snapshots"].array()[found].object();
        auto scopes=state["scopes"].object();auto owner=scopes[key].object();
        if(owner.empty())owner={{"workspace",c.workingDirectory},{"revision",std::to_string(c.workspaceRevision)},{"initial",ii::json::Object{}}};
        ii::json::Object files;const auto initial=owner["initial"].object();
        for(auto it=initial.begin();it!=initial.end();++it){c.cancellation.throwIfCancelled();files[it->first]=capture(it->first,c);}
        scopes[key]=owner;state["scopes"]=scopes;
        ii::json::Object snapshot{{"message_id",id},{"scope",key},{"timestamp",ii::core::iso_utc(ii::core::unix_millis(std::chrono::system_clock::now()))},{"files",files}};
        auto snaps=state["snapshots"].array();snaps.push_back(snapshot);while(snaps.size()>snapshotLimit)snaps.erase(snaps.begin());state["snapshots"]=snaps;
        state["sequence"]=state["sequence"].integer()+1;return snapshot;
    }
    void save(const ToolContext& c){
        auto scopes=state["scopes"].object();std::set<std::string> retained;
        for(const auto& v:state["snapshots"].array())retained.insert(v.object()["scope"].text());
        for(auto it=scopes.begin();it!=scopes.end();)if(!retained.contains(it->first)){const auto key=it->first;++it;scopes.erase(key);}else ++it;
        state["scopes"]=scopes;validate(c);const auto bytes=ii::json::serialize(state);
        check(bytes.size()<=stateLimit,"Checkpoint journal exceeds 16 MiB",ErrorCode::ResourceLimit);c.cancellation.throwIfCancelled();write(dir+"/state.json",bytes);
        // Only delete unreachable content-addressed blobs after the new manifest
        // is durable. First versions remain reachable for older checkpoints.
        std::set<std::string> live;auto collect=[&](const ii::json::Object& files){for(const auto& v:files)if(v.second.object()["exists"].flag())live.insert(v.second.object()["sha256"].text()+".blob");};
        for(const auto& o:scopes)collect(o.second.object()["initial"].object());for(const auto& o:state["snapshots"].array())collect(o.object()["files"].object());
        for(const auto& name:iiFileProvider::fsio::PathInfo(dir).names({.suffix=".blob", .kind=iiFileProvider::fsio::Listing::Kind::files, .rejectLinks=true}))if(!live.contains(name)&&digest(name.substr(0,name.size()-(5))))(void)iiFileProvider::fsio::removeFile(dir+'/'+name);
    }
};
}
FileCheckpoints::FileCheckpoints(std::string directory):directory_(iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(directory).absolute()).lexically_normal())){
    check(!ii::core::trim_ascii(directory).empty(),"Checkpoint directory is required",ErrorCode::InvalidArgument);plainPath(directory_);
}
ii::json::Object FileCheckpoints::checkpoint(const std::string& id,const ToolContext& c)const{
    Journal journal(directory_,c);const auto value=journal.add(id,c);journal.save(c);return {{"message_id",value["message_id"]},{"timestamp",value["timestamp"]},{"tracked_files",value["files"].object().size()}};
}
void FileCheckpoints::track(const std::string& path,const std::optional<std::string>& before,const ToolContext& c)const{
    Journal j(directory_,c);target(path,c,directory_);check(before?read(path,fileLimit)==*before:!iiFileProvider::fsio::PathInfo(path).exists(),"File changed before checkpointing");
    const auto id=c.fileCheckpointId.empty()?uuid():c.fileCheckpointId,key=scope(c);j.add(id,c);
    auto scopes=j.state["scopes"].object();auto owner=scopes[key].object(),initial=owner["initial"].object();
    auto snaps=j.state["snapshots"].array();const int index=j.find(id,key);auto snap=snaps[index].object(),files=snap["files"].object();
    if(!files.contains(path)){const auto backup=j.capture(path,c);if(!initial.contains(path))initial[path]=backup;files[path]=backup;}
    owner["initial"]=initial;scopes[key]=owner;j.state["scopes"]=scopes;snap["files"]=files;snaps[index]=snap;j.state["snapshots"]=snaps;j.save(c);
}
ii::json::Object FileCheckpoints::list(const ToolContext& c)const{
    Journal j(directory_,c);ii::json::Array result;const auto key=scope(c);
    int tracked=0;for(const auto& value:j.state["scopes"].object())tracked+=value.second.object()["initial"].object().size();
    for(const auto& v:j.state["snapshots"].array()){const auto o=v.object();if(o["scope"]==key)result.push_back(ii::json::Object{{"message_id",o["message_id"]},{"timestamp",o["timestamp"]},{"tracked_files",o["files"].object().size()}});}
    return {{"enabled",true},{"snapshots",result},{"sequence",j.state["sequence"]},{"total_tracked_files",tracked},{"max_snapshots",snapshotLimit},{"workspace",c.workingDirectory},{"workspace_revision",std::to_string(c.workspaceRevision)}};
}
void FileCheckpoints::fork(const ToolContext& c,const std::string& destination,const std::optional<std::vector<std::string>>& retained)const{
    c.cancellation.throwIfCancelled();
    validId(c.sessionId);validId(destination);check(destination!=c.sessionId,"Checkpoint fork requires a new owner",ErrorCode::InvalidArgument);
    const auto path=iiFileProvider::fsio::PathInfo(directory_).join(destination);plainPath(path);
    check(!iiFileProvider::fsio::PathInfo(path).exists(),"Checkpoint fork target already exists",ErrorCode::AlreadyExists);
    const auto source=iiFileProvider::fsio::PathInfo(directory_).join(c.sessionId);plainPath(source+"/state.json");
    if(!iiFileProvider::fsio::PathInfo(source+"/state.json").exists())return;
    Journal original(directory_,c);auto state=original.state;auto snapshots=state["snapshots"].array();
    if(retained){const std::set<std::string> ids(retained->cbegin(),retained->cend());
        ii::json::Array keep;for(const auto& v:snapshots)if(ids.contains(v.object()["message_id"].text()))keep.push_back(v);snapshots=keep;
        ii::json::Object scopes;for(const auto& v:snapshots){const auto snap=v.object();const auto key=snap["scope"].text();
            auto owner=state["scopes"].object()[key].object();auto initial=scopes[key].object()["initial"].object();const auto originals=owner["initial"].object(),files=snap["files"].object();
            for(auto f=files.begin();f!=files.end();++f)initial[f->first]=originals[f->first];owner["initial"]=initial;scopes[key]=owner;}
        state["scopes"]=scopes;state["sequence"]=snapshots.size();
    }
    state["snapshots"]=snapshots;state["session_id"]=destination;
    check(iiFileProvider::fsio::createDirectoryExclusive(path),"Checkpoint fork target already exists or cannot be created");
    struct Guard{std::string path;bool keep=false;~Guard(){if(!keep)detail::removeOwnedDirectory(path);}} guard{path};
    auto context=c;context.sessionId=destination;Journal targetJournal(directory_,context);targetJournal.state=state;targetJournal.validate(context);
    ii::json::Object blobs;auto collect=[&](const ii::json::Object& files){for(const auto& v:files){const auto b=v.second.object();if(!b["exists"].flag())continue;
        const auto id=b["sha256"].text();check(!blobs.contains(id)||blobs[id]==b["bytes"],"Conflicting checkpoint blob sizes",ErrorCode::ProtocolError);blobs[id]=b["bytes"];}};
    for(const auto& v:state["scopes"].object())collect(v.second.object()["initial"].object());for(const auto& v:snapshots)collect(v.object()["files"].object());
    std::int64_t total=0;for(auto it=blobs.begin();it!=blobs.end();++it){c.cancellation.throwIfCancelled();
        const auto bytes=read(original.dir+'/'+it->first+".blob",fileLimit);check(bytes.size()==it->second.integer()&&hash(bytes)==it->first,"Checkpoint fork blob digest mismatch",ErrorCode::ProtocolError);
        total+=bytes.size();check(total<=blobLimit,"Checkpoint fork exceeds blob limit",ErrorCode::ResourceLimit);write(path+'/'+it->first+".blob",bytes);}
    targetJournal.save(context);guard.keep=true;
}
ii::json::Object FileCheckpoints::rewind(const std::string& id,bool dryRun,const ToolContext& c,const std::string& expected)const{
    validId(id);Journal j(directory_,c);const auto key=scope(c);const int index=j.find(id,key);
    check(index>=0,"Checkpoint not found in the current workspace",ErrorCode::NotFound);
    const auto snap=j.state["snapshots"].array()[index].object(),initial=j.state["scopes"].object()[key].object()["initial"].object(),files=snap["files"].object();
    struct Change {std::string path;ii::json::Object before,after;std::string bytes;};std::vector<Change> pending;ii::json::Array changes,names,identities;
    for(auto it=initial.begin();it!=initial.end();++it){
        c.cancellation.throwIfCancelled();const auto path=it->first;target(path,c,directory_);const auto after=files.contains(path)?files[path].object():it->second.object();
        const auto before=current(path);std::string bytes;
        if(after["exists"].flag()){bytes=read(j.dir+'/'+after["sha256"].text()+".blob",fileLimit);check(bytes.size()==after["bytes"].integer()&&hash(bytes)==after["sha256"].text(),"Checkpoint blob digest mismatch",ErrorCode::ProtocolError);}
        identities.push_back(ii::json::Object{{"path",path},{"before",before},{"after",after}});
        if(before==after)continue;
        pending.push_back({path,before,after,bytes});names.push_back(path);
        changes.push_back(ii::json::Object{{"path",path},{"operation",!after["exists"].flag()?"delete":!before["exists"].flag()?"create":"modify"},{"before_bytes",before["bytes"].integer()},{"after_bytes",after["bytes"].integer()}});
    }
    const auto fingerprint=hash(ii::json::serialize(ii::json::Object{{"checkpoint",id},{"scope",key},{"files",identities}}));
    check(expected.empty()||expected==fingerprint,"Files changed after rewind preview",ErrorCode::InvalidArgument);
    ii::json::Object result{{"canRewind",true},{"message_id",id},{"dryRun",dryRun},{"complete",true},{"filesChanged",names},{"changes",changes},{"fingerprint",fingerprint},{"filesRestored",ii::json::Array{}}};
    check(ii::json::serialize(result).size()<=512*1024,"Checkpoint preview exceeds 512 KiB",ErrorCode::ResourceLimit);
    if(dryRun)return result;
    ii::json::Array restored,errors;
    for(const auto& item:pending){try{
        c.cancellation.throwIfCancelled();target(item.path,c,directory_);check(current(item.path)==item.before,"File changed while rewinding");
        if(item.after["exists"].flag()){
            check(iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(item.path).parent()),"Cannot create restore directory");target(item.path,c,directory_);
            write(item.path,item.bytes,std::filesystem::perms(item.after["permissions"].int32()));
        }else check(iiFileProvider::fsio::removeFile(item.path),"Cannot remove file created after checkpoint");
        restored.push_back(item.path);
    }catch(const Error& e){errors.push_back(ii::json::Object{{"path",item.path},{"error",std::string(e.what())},{"cancelled",e.code()==ErrorCode::Cancelled}});break;}}
    result["filesRestored"]=restored;result["complete"]=errors.empty();result["errors"]=errors;return result;
}
}
