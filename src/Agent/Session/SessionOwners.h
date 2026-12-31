#pragma once



#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>

#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <filesystem>

#include <AgentFiles.h>

#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent::detail {
// Private ownership overrides for host-owned background execution stores.
// The containing store holds its process ownership lock and mutex. A single
// atomic file changes the owner of a batch without rewriting live job records.
class SessionOwners {
public:
    SessionOwners(std::string path,int maximum):path_(std::move(path)),maximum_(maximum) {
        if(iiFileProvider::fsio::PathInfo(path_).linked())throw Error(ErrorCode::StorageFailure,"Session owner table is a symlink");
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path_);if(!std::filesystem::exists(filePathForIO))return;
        if(!agent_files::openRead(file,filePathForIO))throw Error(ErrorCode::StorageFailure,"Cannot read session owner table");
        const auto bytes=agent_files::read(file,8*1024*1024+1);const auto doc=ii::json::read_document(bytes).value_or(ii::json::Item{});
        if(bytes.size()>8*1024*1024||!(file.pos()==file.size())||!doc.is_object()
            ||doc.object().keys()!=std::vector<std::string>{"owners","schema"}||doc.object()["schema"]!="iisacc.agent.owners/1"||!doc.object()["owners"].is_object())
            throw Error(ErrorCode::ProtocolError,"Invalid session owner table");
        owners_=doc.object()["owners"].object();validate(owners_);
    }
    std::string owner(const std::string& id,const std::string& original) const {return owners_.field(id).text(original);}
    void validateKnown(const std::set<std::string>& ids) const {
        for(auto it=owners_.begin();it!=owners_.end();++it)if(!ids.contains(it->first))
            throw Error(ErrorCode::ProtocolError,"Session owner table names an unknown execution");
    }
    void transfer(const std::vector<std::string>& ids,const std::string& owner) {
        if(ids.empty())return;
        auto next=owners_;for(const auto& id:ids)next[id]=owner;validate(next);
        if(iiFileProvider::fsio::PathInfo(path_).linked())throw Error(ErrorCode::StorageFailure,"Session owner table is a symlink");
        const auto bytes=ii::json::serialize(ii::json::Object{{"schema","iisacc.agent.owners/1"},{"owners",next}})+'\n';
        if(bytes.size()>8*1024*1024)throw Error(ErrorCode::ResourceLimit,"Session owner table exceeds byte limit");
        iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(path_);
        if(!agent_files::stage(file,filePathForSave)||!file.setPermissions(std::filesystem::perms::owner_read|std::filesystem::perms::owner_write)
            ||agent_files::write(file.device(),bytes)!=bytes.size()||!file.commit().succeeded)throw Error(ErrorCode::StorageFailure,"Cannot publish session owner table");
        owners_=std::move(next);
    }
private:
    std::string path_;int maximum_;ii::json::Object owners_;
    void validate(const ii::json::Object& value) const {
        if(value.size()>maximum_)throw Error(ErrorCode::ResourceLimit,"Session owner table exceeds execution limit");
        for(auto it=value.begin();it!=value.end();++it)
            if(it->first.empty()||it->first.size()>128||it->first.contains('\0')||!it->second.is_text()
                ||it->second.text().empty()||it->second.text().size()>512||it->second.text().contains('\0'))
                throw Error(ErrorCode::ProtocolError,"Invalid session owner identity");
    }
};
}
