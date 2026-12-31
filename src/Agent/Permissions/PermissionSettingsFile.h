#include <iiFileProviderStorage.h>
#pragma once



#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>

#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <cstdint>
#include <filesystem>

#include <AgentFiles.h>

#include <RequestId.h>

#include <iiMultimodalAgent/Inference.h>
#include <chrono>
#include <optional>
#include <thread>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace iiMultimodalAgent::agent::detail {
// An advisory lock plus an atomic replacement of one settings file. POSIX
// writes stay anchored to the opened directory, including across rename races.
class PermissionSettingsFile {
    std::string path_,name_;int maximum_;
    std::optional<std::string> before_;
#if defined(__unix__) || defined(__APPLE__)
    struct Descriptor {
        int value=-1;~Descriptor(){if(value>=0)::close(value);}
        void reset(int next){if(value>=0)::close(value);value=next;}
    } directory_,lock_;
#else
    std::unique_ptr<iiFileProvider::native::FileLease> lock_;
#endif
    static void require(bool value,const std::string& text) {if(!value)throw Error(ErrorCode::StorageFailure,text);}
    std::optional<std::string> read() const {
#if defined(__unix__) || defined(__APPLE__)
        const int fd=iiFileProvider::native::openFileAt(directory_.value,std::string(name_).data(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if(fd<0){if(errno==ENOENT)return std::nullopt;throw Error(ErrorCode::StorageFailure,"Cannot safely read permission settings");}
        struct stat status{};
        if(::fstat(fd,&status)||!S_ISREG(status.st_mode)){::close(fd);throw Error(ErrorCode::StorageFailure,"Permission settings must be a regular file");}
        iiFileProvider::native::Device file(false);try{file.attach(fd,true,{.read=true});}catch(...){::close(fd);throw Error(ErrorCode::StorageFailure,"Cannot read permission settings");}
#else
        iiFileProvider::fsio::PathInfo info(path_);if(!info.exists()&&!info.linked())return std::nullopt;
        require(!info.linked()&&info.regular(),"Permission settings must be a regular file");
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path_);require(agent_files::openRead(file,filePathForIO),"Cannot read permission settings");
#endif
        const auto data=agent_files::read(file,std::int64_t(maximum_)+1);require(!file.failed(),"Cannot read permission settings");
        if(data.size()>maximum_||!(file.pos()==file.size()))throw Error(ErrorCode::ResourceLimit,"Permission settings exceed file limit");return data;
    }
public:
    PermissionSettingsFile(const std::string& root,const std::string& path,int maximum,int timeoutMs,const CancellationToken& token)
        :path_(iiFileProvider::fsio::text(iiFileProvider::fsio::path(path).lexically_normal())),name_(iiFileProvider::fsio::PathInfo(path).name()),maximum_(maximum) {
        token.throwIfCancelled();const auto relative=iiFileProvider::fsio::PathInfo(root).relative(path_);
        require(relative!=".."&&!relative.starts_with("../")&&!iiFileProvider::fsio::path(relative).is_absolute(),"Permission settings escape authority root");
        require(iiFileProvider::fsio::ensureDirectory(root),"Cannot create permission settings authority directory");
#if defined(__unix__) || defined(__APPLE__)
        directory_.reset(iiFileProvider::native::openFile(std::string(iiFileProvider::fsio::PathInfo(root).canonical()).data(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW));
        require(directory_.value>=0,"Cannot open permission settings authority directory");
        const auto parts=ii::core::split_fields(relative, '/');
        for(std::ptrdiff_t i=0;i+1<parts.size();++i) {
            token.throwIfCancelled();const auto part=std::string(parts[i]);
            if(iiFileProvider::native::makeDirectoryAt(directory_.value,part.data(),0700)&&errno!=EEXIST)throw Error(ErrorCode::StorageFailure,"Cannot create permission settings directory");
            const int next=iiFileProvider::native::openFileAt(directory_.value,part.data(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
            require(next>=0,"Cannot safely open permission settings directory");directory_.reset(next);
        }
        const auto name=std::string("."+name_+".iillm-permissions.lock");
        const auto until=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeoutMs);
        const int flags=O_RDWR|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK;
        for(;;) {
            token.throwIfCancelled();lock_.reset(iiFileProvider::native::openFileAt(directory_.value,name.data(),flags));
            if(lock_.value>=0)break;
            int error=errno;
            if(error==ENOENT) {
                // Separate creation from reopening. Concurrent O_CREAT opens
                // can report ENOENT on the tested APFS host during first use.
                lock_.reset(iiFileProvider::native::openFileAt(directory_.value,name.data(),flags|O_CREAT|O_EXCL,0600));
                if(lock_.value>=0)break;error=errno;
            }
            require(error==EEXIST||error==ENOENT||error==EINTR,"Cannot open permission settings lock (errno "+std::to_string(error)+")");
            if(std::chrono::steady_clock::now()>=until)throw Error(ErrorCode::Timeout,"Permission settings lock open timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        struct stat status{};
        require(::fstat(lock_.value,&status)==0&&S_ISREG(status.st_mode)&&status.st_nlink==1,"Invalid permission settings lock");
        while(::flock(lock_.value,LOCK_EX|LOCK_NB)) {
            require(errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR,"Cannot lock permission settings");token.throwIfCancelled();
            if(std::chrono::steady_clock::now()>=until)throw Error(ErrorCode::Timeout,"Permission settings lock timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
#else
        auto current=iiFileProvider::fsio::PathInfo(root).parent();const auto parts=ii::core::split_fields(relative, '/');
        for(std::ptrdiff_t i=0;i+1<parts.size();++i){current+='/'+parts[i];require(!iiFileProvider::fsio::PathInfo(current).linked()&&iiFileProvider::fsio::ensureDirectory(current),"Invalid permission settings directory");}
        lock_=std::make_unique<iiFileProvider::native::FileLease>(iiFileProvider::fsio::PathInfo(path_).parent()+"/."+name_+".iillm-permissions.lock");
        const auto until=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeoutMs);
        while(!lock_->acquire()){require(lock_->failure()==iiFileProvider::native::FileCode::Conflict,"Cannot lock permission settings");token.throwIfCancelled();
            if(std::chrono::steady_clock::now()>=until)throw Error(ErrorCode::Timeout,"Permission settings lock timeout");std::this_thread::sleep_for(std::chrono::milliseconds(10));}
#endif
        token.throwIfCancelled();before_=read();
    }
    const std::optional<std::string>& bytes()const{return before_;}
    void commit(const std::string& data) {
        if(before_&&*before_==data)return;
        require(data.size()<=maximum_,"Updated permission settings exceed file limit");
        require(read()==before_,"Permission settings changed outside the update lock");
#if defined(__unix__) || defined(__APPLE__)
        const auto temporary=std::string("."+name_+"."+iiLocalLLM::detail::requestId()+".tmp");
        struct Cleanup {int directory;std::string name;~Cleanup(){if(!name.empty())::unlinkat(directory,name.data(),0);}} cleanup{directory_.value,temporary};
        Descriptor file;file.reset(iiFileProvider::native::openFileAt(directory_.value,temporary.data(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600));
        require(file.value>=0,"Cannot create permission settings replacement");std::ptrdiff_t offset=0;
        while(offset<data.size()) {const auto written=::write(file.value,data.data()+offset,size_t(data.size()-offset));
            if(written<0&&errno==EINTR)continue;require(written>0,"Cannot write permission settings replacement");offset+=written;}
        require(::fsync(file.value)==0,"Cannot synchronize permission settings replacement");
        require(read()==before_,"Permission settings changed before publication");
        require(::renameat(directory_.value,temporary.data(),directory_.value,std::string(name_).data())==0,"Cannot publish permission settings replacement");
        cleanup.name.clear();
        // Some filesystems do not support directory fsync. Publication is still
        // atomic there; crash durability depends on that filesystem.
        if(::fsync(directory_.value)&&errno!=EINVAL&&errno!=ENOTSUP)throw Error(ErrorCode::StorageFailure,"Cannot synchronize permission settings directory after publication");
#else
        iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(path_);
        require(agent_files::stage(file,filePathForSave),"Cannot create permission settings replacement");
        require(file.setPermissions(std::filesystem::perms::owner_read|std::filesystem::perms::owner_write)&&agent_files::write(file.device(),data)==data.size(),"Cannot write permission settings replacement");
        require(read()==before_&&file.commit().succeeded,"Cannot publish permission settings replacement");
#endif
        before_=data;
    }
};
}
