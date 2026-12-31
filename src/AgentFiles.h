#pragma once
#include <array>

#include <PathInfo.h>
#include <iiFileProviderCompatibility.h>
#include <chrono>
#include <thread>
#include <utility>

#include <iiFileProviderNativeDevice.h>
#include <iiFileProviderPresentation.h>
#include <algorithm>
#include <limits>
#include <string_view>

namespace agent_files {
// Decouple provider failures from the agent error categories chosen by the
// individual tools. I/O is always scoped to the caller's descriptor or stage.
inline bool stage(iiFileProvider::native::AtomicSave& save,const std::filesystem::path& path) {
    try { save.open(path); return true; }
    catch(const std::runtime_error&) { return false; }
}
inline bool openRead(iiFileProvider::native::Device& input,const std::filesystem::path& path) {
    try { input.open(path,{.read=true,.existing=true,.noFollow=true}); return true; }
    catch(const iiFileProvider::native::FileError&) { return false; }
}
inline bool openNew(iiFileProvider::native::Device& output,const std::filesystem::path& path) {
    try { output.open(path,{.write=true,.exclusive=true,.noFollow=true,.permissions=std::filesystem::perms(0600)}); return true; }
    catch(const iiFileProvider::native::FileError&) { return false; }
}
inline bool openWrite(iiFileProvider::native::Device& output,const std::filesystem::path& path) {
    try { output.open(path,{.write=true,.truncate=true,.noFollow=true,.permissions=std::filesystem::perms(0600)}); return true; }
    catch(const iiFileProvider::native::FileError&) { return false; }
}
// Read no more than the supplied bound. Accumulate short reads, including
// those from pipes. The caller can request one extra byte to detect overflow.
inline std::string read(iiFileProvider::native::Device& input,std::int64_t limit) {
    std::string out;
    if(limit<0) throw iiFileProvider::native::FileError("Invalid read bound");
    while(limit>0) {
        const auto size=std::min<std::int64_t>(limit,65536);
        const auto offset=out.size();
        out.resize(offset+size);
        auto count=input.read(out.data()+offset,size);
        if(count<0) throw iiFileProvider::native::FileError("Cannot read agent input");
        out.resize(offset+count);
        if(!count) break;
        limit-=count;
    }
    return out;
}
inline std::int64_t write(iiFileProvider::native::Device& output,std::string_view bytes) {
    if(bytes.size()>std::numeric_limits<std::int64_t>::max())return -1;
    std::int64_t offset=0;
    while(static_cast<std::size_t>(offset)<bytes.size()) {
        const auto count=output.write(bytes.data()+offset,bytes.size()-offset);
        if(count<=0)return -1;
        offset+=count;
    }
    return offset;
}

/// Seekable JSONL devices only. Never take ownership or consume part of the
/// next record, including when the caller stops at a strict page byte limit.
inline std::string line(iiFileProvider::native::Device& input,std::int64_t limit) {
    std::string record;
    std::array<char,4096> block;
    while(limit>0) {
        auto count=input.read(block.data(),std::min<std::int64_t>(block.size(),limit));
        if(count<0)throw iiFileProvider::native::FileError("Cannot read transcript");
        if(!count)break;
        std::string_view bytes(block.data(),count);
        const auto end=bytes.find('\n');
        if(end==std::string_view::npos) {
            record.append(bytes);limit-=count;continue;
        }
        record.append(bytes.substr(0,end+1));
        if(end+1<bytes.size()&&!input.seek(input.pos()-count+std::int64_t(end)+1))
            throw iiFileProvider::native::FileError("Cannot restore transcript position");
        break;
    }
    return record;
}
/// Sessions never create missing transcripts when reopening an existing ID.
inline bool openTranscript(iiFileProvider::native::Device& file,const std::filesystem::path& path) {
    try{file.open(path,{.read=true,.write=true,.existing=true,.noFollow=true});return file.isOpen();}
    catch(const iiFileProvider::native::FileError&){return false;}
}
/// Faults such as a full disk must trigger the caller's append rollback.
inline bool appendRecord(iiFileProvider::native::Device& file,std::string_view bytes) {
    try{
        if(write(file,bytes)!=std::int64_t(bytes.size()))return false;
        file.flush();return !file.failed();
    }catch(const iiFileProvider::native::FileError&){return false;}
}
/// Use the filesystem's epoch conversion; conversion through 'now' would cause
/// identical snapshots to diverge across successive reads.
inline std::int64_t modified(const std::filesystem::path& path) {
    using namespace std::chrono;
    const auto time=std::filesystem::last_write_time(path);
    return duration_cast<milliseconds>(file_clock::to_sys(time).time_since_epoch()).count();
}

// Polling is deliberately outside FileProvider. Each owner chooses its own
// cancellation and timeout policy while all processes share one lease format.
inline bool acquireFor(iiFileProvider::native::FileLease& lease,int timeoutMs) {
    using namespace std::chrono;
    const auto deadline=steady_clock::now()+milliseconds(timeoutMs);
    do {
        if(lease.acquire())return true;
        if(lease.failure()!=iiFileProvider::native::FileCode::Conflict)return false;
        if(steady_clock::now()>=deadline)return false;
        std::this_thread::sleep_for(milliseconds(5));
    }while(true);
}
/// Streaming traversal with no follow-links option. Do not collect an
/// unbounded tree before the caller applies its scan budget and cancellation.
class DirectoryWalk final {
    std::vector<std::filesystem::directory_iterator> pending_;
    iiFileProvider::fsio::Listing filter_;
    bool recursive_;
    std::string next_, current_;
    void enter(const std::filesystem::path& dir) {
        if(!iiFileProvider::fsio::ordinary(dir,true))return;
        std::error_code ec;
        auto entries=std::filesystem::directory_iterator(dir,ec);
        if(ec)throw std::filesystem::filesystem_error("Cannot enumerate agent directory",dir,ec);
        pending_.push_back(std::move(entries));
    }
public:
    DirectoryWalk(std::string_view root, iiFileProvider::fsio::Listing filter, bool recursive)
        :filter_(std::move(filter)),recursive_(recursive) { enter(iiFileProvider::fsio::path(root)); }
    bool hasNext() {
        using Kind=iiFileProvider::fsio::Listing::Kind;
        while(next_.empty() && !pending_.empty()) {
            auto& cursor=pending_.back();
            if(cursor==std::filesystem::directory_iterator{}){pending_.pop_back();continue;}
            const auto entry=cursor->path();
            ++cursor;
            const iiFileProvider::fsio::PathInfo info(iiFileProvider::fsio::text(entry));
            if(!filter_.hidden && info.name().starts_with('.')) continue;
            if(info.linked()) {
                if(filter_.rejectLinks)continue;
            } else if(recursive_ && info.directory())enter(entry);
            if(!info.name().starts_with(filter_.prefix)||!info.name().ends_with(filter_.suffix))continue;
            if(filter_.kind==Kind::files && !info.regular())continue;
            if(filter_.kind==Kind::directories && !info.directory())continue;
            next_=info.spelling();
        }
        return !next_.empty();
    }
    std::string next() {
        if(!hasNext())throw std::out_of_range("Directory traversal complete");
        current_=std::exchange(next_,{});
        return current_;
    }
    iiFileProvider::fsio::PathInfo current()const{return iiFileProvider::fsio::PathInfo(current_);}
};
/// Only explicit, previously validated transaction directories can be
/// passed here. Refuse roots and links even on rollback.
inline bool removeOwned(std::string_view name) {
    const auto location=iiFileProvider::fsio::path(name);
    if(!location.is_absolute() || location==location.root_path() || !iiFileProvider::fsio::ordinary(location,true)
        || location!=location.lexically_normal() || location.filename()==".." || location.filename()==".")return false;
    iiFileProvider::native::Presentation::cancelPending(location);
    std::error_code error;
    std::filesystem::remove_all(location,error);
    return !error;
}
} // namespace agent_files
