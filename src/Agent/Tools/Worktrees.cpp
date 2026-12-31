#include <set>
#include <openssl/evp.h>
#include <algorithm>
#include <iiSDKCore/Process/Process.h>
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <AgentFiles.h>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Worktrees.h>
#include <iiMultimodalAgent/agent/ShellProcess.h>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool value,const std::string& message,ErrorCode code=ErrorCode::InvalidArgument){if(!value)throw Error(code,message);}
std::string digest(const std::string& bytes){return std::string(iiFileProvider::native::sha256(bytes));}
std::string canonical(const std::string& path){return iiFileProvider::fsio::PathInfo(path).canonical();}
void keys(const ii::json::Object& value,const std::vector<std::string>& allowed){for(auto it=value.begin();it!=value.end();++it)require(std::ranges::contains(allowed, it->first),"Unknown worktree argument: "+it->first);}
void slug(const std::string& name){
    require(!name.empty()&&name.size()<=64,"Worktree name must contain 1 to 64 characters");
    static const agent_text::Pattern segment("\\A[A-Za-z0-9._-]+\\z");
    for(const auto& part:ii::core::split_fields(name, '/'))require(part!="."&&part!=".."&&segment.search(part).matched(),"Invalid worktree name segment");
}
std::string flat(std::string name){slug(name);return agent_text::substitute(name,'/','+');}
void input(const ii::json::Object& args,bool entering){
    keys(args,entering?std::vector<std::string>{"name"}:std::vector<std::string>{"action","discard_changes"});
    if(entering){if(args.contains("name")){require(args["name"].is_text(),"Worktree name must be a string");slug(args["name"].text());}}
    else {require(args["action"].is_text()&&(args["action"]=="keep"||args["action"]=="remove"),"Worktree action must be keep or remove");
        require(!args.contains("discard_changes")||args["discard_changes"].is_boolean(),"discard_changes must be boolean");}
}
void directory(const std::string& path,bool create){
    require(iiFileProvider::fsio::path(path).is_absolute()&&!iiFileProvider::fsio::PathInfo(path).root(),"Worktree directory must be an absolute non-root path");
    const auto location=iiFileProvider::fsio::path(path).lexically_normal();
    auto base=location.root_path();
    for(const auto& component:location.relative_path()){
        base/=component;const auto current=iiFileProvider::fsio::text(base);iiFileProvider::fsio::PathInfo info(current);
        require(!info.linked(),"Worktree directory contains a symbolic link",ErrorCode::Unauthorized);
        if(!info.exists())require(create&&iiFileProvider::fsio::ensureDirectory(current)&&!info.linked(),"Cannot create worktree directory",ErrorCode::StorageFailure);
        require(info.directory(),"Worktree directory is not a directory",ErrorCode::StorageFailure);
    }
    require(canonical(path)==iiFileProvider::fsio::text(iiFileProvider::fsio::path(path).lexically_normal()),"Worktree directory changed identity",ErrorCode::Unauthorized);
}
ToolDefinition definition(bool entering,bool deferred){
    ToolDefinition result;result.name=entering?"EnterWorktree":"ExitWorktree";
    result.description=entering?"Create or resume an owned isolated worktree and switch this session into it. Use only when the user asks for a worktree. Name is optional, up to 64 ASCII characters with slash-separated segments.":
        "Leave this session's worktree and return to the original directory. keep preserves all work. remove deletes the owned worktree and branch; changed files or new commits require discard_changes=true. Use only when the user asks to leave.";
    result.inputSchema={{"type","object"},{"additionalProperties",false},{"properties",entering?
        ii::json::Object{{"name",ii::json::Object{{"type","string"},{"minLength",1},{"maxLength",64}}}}:
        ii::json::Object{{"action",ii::json::Object{{"type","string"},{"enum",ii::json::Array{"keep","remove"}}}},{"discard_changes",ii::json::Object{{"type","boolean"}}}}}};
    if(!entering)result.inputSchema["required"]=ii::json::Array{"action"};
    result.outputSchema={{"type","object"}};result.deferred=deferred;result.metadata={{"source","builtin.worktree"}};
    return result;
}
}
class Worktrees::Impl {
public:
    std::string stateDirectory;WorktreeOptions options;
    Impl(std::string state,WorktreeOptions config):options(std::move(config)){
        require(!state.empty()&&options.commandTimeoutMs>=100&&options.commandTimeoutMs<=600000&&options.maxOutputBytes>=1024&&options.maxOutputBytes<=16*1024*1024,"Invalid worktree configuration");
        require(!options.gitProgram.empty()&&!options.gitProgram.contains('\0'),"Invalid Git program");
        require(!options.baseRef.contains('\0')&&options.baseRef.size()<=4096,"Invalid worktree base ref");
        if(!options.directory.empty())require(iiFileProvider::fsio::path(options.directory).is_absolute(),"Worktree storage must be absolute");
        for(const auto& path:options.sparsePaths)require(!path.empty()&&!iiFileProvider::fsio::path(path).is_absolute()&&!std::ranges::contains(ii::core::split_fields(path, '/'), "..")&&!path.contains('\0')&&!path.starts_with('-'),"Invalid sparse checkout path");
        stateDirectory=iiFileProvider::fsio::PathInfo(state).absolute();directory(stateDirectory,true);
        require(iiFileProvider::fsio::setMode(stateDirectory,
                std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec),"Cannot protect worktree state",ErrorCode::StorageFailure);
    }
    std::string statePath(const std::string& owner)const{
        static const agent_text::Pattern id("\\A[A-Za-z0-9_-]{1,128}\\z");require(id.search(owner).matched(),"Invalid worktree owner");
        return iiFileProvider::fsio::PathInfo(stateDirectory).join(owner+".json");
    }
    std::unique_ptr<iiFileProvider::native::FileLease> lock(const std::string& owner)const{
        directory(stateDirectory,false);auto result=std::make_unique<iiFileProvider::native::FileLease>(statePath(owner)+".lock");require(result->acquire(),"Worktree owner is busy",ErrorCode::ModelInUse);return result;
    }
    ii::json::Object load(const std::string& owner)const{
        directory(stateDirectory,false);const auto path=statePath(owner);const iiFileProvider::fsio::PathInfo info(path);
        require(!info.linked(),"Worktree state must not be a symbolic link",ErrorCode::Unauthorized);
        if(!info.exists())return {{"schema","iisacc.worktrees/1"},{"owner",owner},{"revision",0},{"active",""},{"owned",ii::json::Object{}}};
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(info.regular()&&info.bytes()<=1024*1024&&agent_files::openRead(file,filePathForIO),"Cannot read worktree state",ErrorCode::StorageFailure);
        auto value=ii::json::read_document(agent_files::read(file,file.size())).value_or(ii::json::Item{});
        require(value.is_object(),"Invalid worktree state",ErrorCode::ProtocolError);const auto object=value.object();
        require(object["schema"]=="iisacc.worktrees/1"&&object["owner"]==owner&&object["revision"].is_number()&&object["revision"].integer()>=0&&object["revision"].number()==object["revision"].integer()&&object["revision"].integer()<9007199254740991LL
            &&object["active"].is_text()&&object["owned"].is_object()&&object["owned"].object().size()<=64,"Invalid worktree state identity",ErrorCode::ProtocolError);
        const auto owned=object["owned"].object();
        require(object["active"].text().empty()||owned.contains(object["active"].text()),"Active worktree record is missing",ErrorCode::ProtocolError);
        for(auto it=owned.begin();it!=owned.end();++it) {
            slug(it->first);require(it->second.is_object(),"Invalid owned worktree record",ErrorCode::ProtocolError);const auto record=it->second.object();
            require(record["sessionId"]==owner&&record["worktreeName"]==it->first&&record["hookBased"].is_boolean()
                &&std::set<std::string>{"creating","active","kept","failed","branch_retained"}.contains(record["phase"].text()),"Invalid worktree record identity",ErrorCode::ProtocolError);
            for(const auto& key:{"originalCwd","worktreePath","repoRoot","commonDirectory","gitDirectory"})if(record.contains(key))
                require(record[key].is_text()&&iiFileProvider::fsio::path(record[key].text()).is_absolute()&&!record[key].text().contains('\0')
                    &&iiFileProvider::fsio::text(iiFileProvider::fsio::path(record[key].text()).lexically_normal())==record[key].text()&&!iiFileProvider::fsio::PathInfo(record[key].text()).root(),"Invalid worktree record path",ErrorCode::ProtocolError);
            require(record.contains("originalCwd"),"Missing original worktree directory",ErrorCode::ProtocolError);
            if(record["phase"]=="active"||record["phase"]=="kept")require(record.contains("worktreePath")&&(record["hookBased"].flag()
                ||(record["worktreeBranch"]=="worktree-"+flat(it->first)&&record.contains("gitDirectory")&&record.contains("commonDirectory")&&record.contains("repoRoot"))),"Incomplete owned worktree",ErrorCode::ProtocolError);
        }
        return object;
    }
    void save(ii::json::Object& value)const{
        const auto path=statePath(value["owner"].text());require(!iiFileProvider::fsio::PathInfo(path).linked(),"Worktree state changed path",ErrorCode::Unauthorized);
        const auto revision=value["revision"].integer();require(revision<9007199254740990LL,"Worktree revision exhausted",ErrorCode::ResourceLimit);value["revision"]=revision+1;
        const auto bytes=ii::json::serialize(value);require(bytes.size()<=1024*1024,"Worktree state exceeds limit",ErrorCode::ResourceLimit);
        iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(path);require(agent_files::stage(file,filePathForSave)&&file.setPermissions(std::filesystem::perms::owner_read|std::filesystem::perms::owner_write)
            &&agent_files::write(file.device(),bytes)==bytes.size()&&file.commit().succeeded,"Cannot persist worktree state",ErrorCode::StorageFailure);
    }
    struct Command {std::string out,error;int code;};
    Command git(const std::string& cwd,const std::vector<std::string>& args,const CancellationToken& token,bool mustSucceed=true)const{
        auto env=ii::process::current_environment().value_or(ii::process::Environment{});
        for(const auto& key:agent_text::keys(env))if(std::set<std::string>{"GIT_DIR","GIT_WORK_TREE","GIT_COMMON_DIR","GIT_INDEX_FILE","GIT_OBJECT_DIRECTORY","GIT_ALTERNATE_OBJECT_DIRECTORIES","GIT_PREFIX","GIT_CONFIG_COUNT"}.contains(key)
            ||key.starts_with("GIT_CONFIG_KEY_")||key.starts_with("GIT_CONFIG_VALUE_"))env.erase(key);
        env.insert_or_assign("GIT_TERMINAL_PROMPT","0");env.insert_or_assign("GIT_ASKPASS","");env.insert_or_assign("SSH_ASKPASS_REQUIRE","never");env.insert_or_assign("GIT_PAGER","cat");env.insert_or_assign("LC_ALL","C");
        Command result;const auto exit=detail::shellProcess(cwd,{},options.commandTimeoutMs,token,{},[&](const std::string& bytes,bool error){
            auto& output=error?result.error:result.out;require(output.size()+bytes.size()<=options.maxOutputBytes,"Git output exceeds worktree limit",ErrorCode::ResourceLimit);output+=bytes;
        },{},&env,options.gitProgram,args);result.code=exit.crashed?-1:exit.code;
        if(mustSucceed)require(result.code==0,"Git worktree operation failed: "+std::string(result.error).substr(0,4096),ErrorCode::RuntimeFailure);
        return result;
    }
    std::string gitText(const std::string& cwd,const std::vector<std::string>& args,const CancellationToken& token,bool required=true)const{
        const auto value=git(cwd,args,token,required);if(value.code!=0)return {};auto bytes=value.out;if(bytes.ends_with('\n'))bytes.erase(bytes.size()-(1));return std::string(bytes);
    }
    std::string origin(const ToolContext& context)const{
        context.cancellation.throwIfCancelled();const auto result=canonical(context.workingDirectory);
        require(!result.empty()&&iiFileProvider::fsio::PathInfo(result).directory(),"Worktree origin must be an existing directory");return result;
    }
    ii::json::Object facts(const std::string& cwd,const CancellationToken& token)const{
        const auto common=canonical(gitText(cwd,{"rev-parse","--path-format=absolute","--git-common-dir"},token));require(!common.empty(),"Cannot resolve Git common directory",ErrorCode::RuntimeFailure);
        const auto listing=ii::core::split_fields(git(cwd,{"worktree","list","--porcelain","-z"},token).out, '\0');std::string main;
        for(const auto& row:listing)if(row.starts_with("worktree ")){main=canonical(std::string(row.substr(9)));break;}
        require(!main.empty(),"Cannot resolve primary Git worktree",ErrorCode::RuntimeFailure);
        return {{"repoRoot",main},{"commonDirectory",common}};
    }
    std::string base(const std::string& repo,const CancellationToken& token)const{
        static const agent_text::Pattern sha("\\A[0-9a-f]{40}([0-9a-f]{24})?\\z");
        auto resolve=[&](const std::string& ref){const auto value=gitText(repo,{"rev-parse","--verify","--end-of-options",ref+"^{commit}"},token,false);return sha.search(value).matched()?value:std::string();};
        if(!options.baseRef.empty()){const auto commit=resolve(options.baseRef);require(!commit.empty(),"Cannot resolve configured worktree base commit");return commit;}
        const auto remoteHead=gitText(repo,{"symbolic-ref","--quiet","refs/remotes/origin/HEAD"},token,false);
        for(const auto& ref:std::vector<std::string>{remoteHead,"refs/remotes/origin/main","refs/remotes/origin/master"})if(!ref.empty()){
            const auto commit=resolve(ref);if(!commit.empty())return commit;
        }
        if(options.fetchMissingBase&&!gitText(repo,{"remote","get-url","origin"},token,false).empty()){
            auto branch=remoteHead.starts_with("refs/remotes/origin/")?remoteHead.substr(20):gitText(repo,{"symbolic-ref","--quiet","--short","HEAD"},token,false);
            if(branch.empty())branch="HEAD";
            if(git(repo,{"fetch","--no-tags","origin",branch},token,false).code==0){const auto commit=resolve("FETCH_HEAD");if(!commit.empty())return commit;}
        }
        const auto commit=resolve("HEAD");require(!commit.empty(),"Git repository has no committed worktree base");return commit;
    }
    void owns(const ii::json::Object& record,const ToolContext& context)const{
        const auto path=record["worktreePath"].text();const auto cwd=origin(context);
        require(record["sessionId"]==context.sessionId&&(cwd==record["originalCwd"]||cwd==path),"Worktree belongs to another owner or workspace",ErrorCode::Unauthorized);
        require(!path.empty()&&canonical(path)==path&&!iiFileProvider::fsio::PathInfo(path).linked(),"Owned worktree path changed or is unavailable",ErrorCode::Unauthorized);
        if(record["hookBased"].flag())return;
        require(gitText(path,{"rev-parse","--show-toplevel"},context.cancellation)==path,"Worktree root changed",ErrorCode::Unauthorized);
        require(canonical(gitText(path,{"rev-parse","--path-format=absolute","--git-dir"},context.cancellation))==record["gitDirectory"].text()
            &&canonical(gitText(path,{"rev-parse","--path-format=absolute","--git-common-dir"},context.cancellation))==record["commonDirectory"].text(),"Worktree Git identity changed",ErrorCode::Unauthorized);
        require(gitText(path,{"symbolic-ref","--quiet","--short","HEAD"},context.cancellation)==record["worktreeBranch"].text(),"Owned worktree branch changed",ErrorCode::Unauthorized);
    }
    std::string contentFingerprint(const std::string& root,const std::vector<std::string>& changed,const CancellationToken& token) const {
        std::vector<std::string> paths;std::int64_t bytes=0;
        std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(),EVP_MD_CTX_free);
        require(hash&&EVP_DigestInit_ex(hash.get(),EVP_sha256(),nullptr)==1,"Cannot initialize worktree digest",ErrorCode::RuntimeFailure);
        auto add=[&](std::string_view part) {
            require(EVP_DigestUpdate(hash.get(),part.data(),part.size())==1,"Cannot update worktree digest",ErrorCode::RuntimeFailure);
        };
        for(const auto& relative:changed) {
            const auto path=iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(root).join(relative)).absolute()).lexically_normal());
            require(path.starts_with(root+'/'),"Changed file escapes worktree",ErrorCode::Unauthorized);paths.push_back(path);
            if(iiFileProvider::fsio::PathInfo(path).directory()&&!iiFileProvider::fsio::PathInfo(path).linked()) {
                agent_files::DirectoryWalk it(path,{.hidden=true},true);
                while(it.hasNext()){token.throwIfCancelled();require(paths.size()<10000,"Worktree removal snapshot exceeds 10000 paths",ErrorCode::ResourceLimit);paths.push_back(it.next());}
            }
        }
        agent_text::unique(paths);std::ranges::sort(paths);
        for(const auto& path:paths) {
            token.throwIfCancelled();iiFileProvider::fsio::PathInfo info(path);add(path);add(std::string(1,'\0'));
            if(info.linked()){add("symlink");std::error_code ec;auto target=std::filesystem::read_symlink(info.nativePath(),ec);require(!ec,"Cannot snapshot worktree link",ErrorCode::StorageFailure);add(iiFileProvider::fsio::text(target));}
            else if(info.directory())add("directory");
            else if(!info.exists())add("missing");
            else {
                require(info.regular(),"Cannot snapshot special worktree file",ErrorCode::InvalidArgument);
                iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openRead(file,filePathForIO),"Cannot snapshot changed worktree file",ErrorCode::StorageFailure);add("file");add(std::to_string(info.bytes())+'\0');
                while(!(file.pos()==file.size())){token.throwIfCancelled();const auto part=agent_files::read(file,65536);require(!part.empty()||!file.failed(),"Cannot read worktree snapshot",ErrorCode::StorageFailure);
                    bytes+=part.size();require(bytes<=64*1024*1024,"Worktree removal snapshot exceeds 64 MiB",ErrorCode::ResourceLimit);add(part);}
            }
            add(std::string(1,'\0'));
        }
        unsigned char digest[EVP_MAX_MD_SIZE];unsigned int length=0;
        require(EVP_DigestFinal_ex(hash.get(),digest,&length)==1,"Cannot finish worktree digest",ErrorCode::RuntimeFailure);
        return std::string(reinterpret_cast<char*>(digest),length);
    }
    ii::json::Object changes(const ii::json::Object& record,const ToolContext& context)const{
        owns(record,context);if(record["hookBased"].flag())return {{"changesKnown",false}};
        const auto path=record["worktreePath"].text();const auto bytes=git(path,{"status","--porcelain=v1","-z","--untracked-files=all","--ignored=matching"},context.cancellation).out;
        const auto entries=ii::core::split_fields(bytes, '\0');int count=0;ii::json::Array files;std::vector<std::string> changed;
        for(std::ptrdiff_t i=0;i<entries.size();++i){const auto& row=entries[i];if(row.empty())continue;
            require(row.size()>=4&&row[2]==' ',"Invalid Git status record",ErrorCode::ProtocolError);++count;require(count<=10000,"Worktree change count exceeds limit",ErrorCode::ResourceLimit);changed.push_back(std::string(row.substr(3)));
            if(files.size()<128)files.push_back(std::string(row.substr(3)));if(row[0]=='R'||row[0]=='C'||row[1]=='R'||row[1]=='C'){require(++i<entries.size()&&!entries[i].empty(),"Missing Git rename source",ErrorCode::ProtocolError);}}
        const auto head=gitText(path,{"rev-parse","--verify","HEAD"},context.cancellation);
        bool valid=false;const auto commits=agent_text::decimal<std::int64_t>(gitText(path,{"rev-list","--count",record["originalHeadCommit"].text()+".."+head},context.cancellation),&valid);
        require(valid&&commits>=0,"Cannot count worktree commits",ErrorCode::ProtocolError);
        return {{"changesKnown",true},{"changedFiles",count},{"commits",commits},{"files",files},{"filesTruncated",count>files.size()},
            {"headCommit",head},{"changeFingerprint",digest(bytes+'\0'+head+contentFingerprint(path,changed,context.cancellation))}};
    }
    ii::json::Object active(const ii::json::Object& state)const{
        const auto name=state["active"].text();require(!name.empty(),"No active worktree belongs to this session",ErrorCode::NotFound);
        auto record=state["owned"].object()[name].object();require(record["phase"]=="active", "Worktree transition needs recovery",ErrorCode::StorageFailure);return record;
    }
    ii::json::Object status(const ToolContext& context,bool detailed=true)const{
        const auto state=load(context.sessionId);const auto cwd=origin(context);
        ii::json::Object value{{"active",!state["active"].text().empty()},{"revision",state["revision"]},{"workingDirectory",cwd},{"originalCwd",cwd}};
        ii::json::Array kept;const auto owned=state["owned"].object();for(auto it=owned.begin();it!=owned.end();++it)if(it->first!=state["active"])
            kept.push_back(ii::json::Object{{"name",it->first},{"worktreePath",it->second.object()["worktreePath"]},{"worktreeBranch",it->second.object()["worktreeBranch"]},{"phase",it->second.object()["phase"]}});
        value["retained"]=kept;if(!value["active"].flag())return value;
        const auto record=owned[state["active"].text()].object();
        require(cwd==record["originalCwd"]||cwd==record["worktreePath"],"Worktree belongs to another workspace",ErrorCode::Unauthorized);
        for(auto it=record.begin();it!=record.end();++it)if(it->first!="gitDirectory"&&it->first!="commonDirectory")value[it->first]=it->second;
        const auto path=record["worktreePath"].text();
        if(record["phase"]=="active"&&canonical(path)==path&&!iiFileProvider::fsio::PathInfo(path).linked())value["workingDirectory"]=path;
        else {value["workingDirectory"]=record["originalCwd"];value["recoveryRequired"]=true;value["changesKnown"]=false;}
        if(detailed)try {const auto summary=changes(record,context);for(auto it=summary.begin();it!=summary.end();++it)value[it->first]=it->second;}
        catch(const Error& error){if(error.code()==ErrorCode::Cancelled)throw;value["changesKnown"]=false;value["recoveryRequired"]=true;value["diagnostic"]=std::string(error.what());}
        return value;
    }
    ToolResult enter(const ii::json::Object& args,const ToolContext& context,std::int64_t expected=-1,const std::string& expectedOrigin={})const{
        input(args,true);const auto cwd=origin(context);require(expectedOrigin.empty()||cwd==expectedOrigin,"Worktree origin changed after permission preview",ErrorCode::Unauthorized);
        auto guard=lock(context.sessionId);auto state=load(context.sessionId);require(expected<0||state["revision"].integer()==expected,"Worktree state changed after permission preview",ErrorCode::ModelInUse);
        require(state["active"].text().empty(),"Already in an owned worktree session",ErrorCode::ModelInUse);
        const auto name=args.contains("name")?args["name"].text():"session-"+iiLocalLLM::detail::requestId().substr(0,12);const auto leaf=flat(name);
        auto owned=state["owned"].object();auto record=owned[name].object();
        if(!record.empty()){
            require(record["phase"]=="kept","Owned worktree requires recovery",ErrorCode::StorageFailure);owns(record,context);record["phase"]="active";
        }else{
            require(owned.size()<64,"Owned worktree limit reached",ErrorCode::ResourceLimit);
            record={{"sessionId",context.sessionId},{"originalCwd",cwd},{"worktreeName",name},{"phase","creating"},{"hookBased",bool(options.create)}};
            try {
            if(options.create){
                owned[name]=record;state["owned"]=owned;save(state);
                const auto path=canonical(options.create(name,context));require(!path.empty()&&iiFileProvider::fsio::PathInfo(path).directory()&&path!=cwd&&!cwd.starts_with(path+'/')&&path!=stateDirectory&&!stateDirectory.starts_with(path+'/')&&!path.starts_with(stateDirectory+'/'),"Worktree hook returned an invalid directory",ErrorCode::RuntimeFailure);record["worktreePath"]=path;
            }else{
                const auto repository=facts(cwd,context.cancellation);for(auto it=repository.begin();it!=repository.end();++it)record[it->first]=it->second;
                const auto repo=record["repoRoot"].text();const auto root=options.directory.empty()?iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(repo).parent()).join(".iilocal-worktrees/"+digest(repo).substr(0,16)):iiFileProvider::fsio::text(iiFileProvider::fsio::path(options.directory).lexically_normal());
                directory(root,true);const auto path=iiFileProvider::fsio::PathInfo(root).join(leaf);const auto branch="worktree-"+leaf;
                require(git(repo,{"check-ref-format","--branch",branch},context.cancellation,false).code==0,"Invalid Git worktree branch name");
                require(!iiFileProvider::fsio::PathInfo(path).exists()&&!iiFileProvider::fsio::PathInfo(path).linked(),"Worktree path already exists",ErrorCode::ModelInUse);
                require(git(repo,{"show-ref","--verify","--quiet","refs/heads/"+branch},context.cancellation,false).code==1,"Worktree branch already exists or cannot be inspected",ErrorCode::ModelInUse);
                const auto commit=base(repo,context.cancellation);record["worktreePath"]=path;record["worktreeBranch"]=branch;record["originalHeadCommit"]=commit;
                record["originalBranch"]=gitText(repo,{"symbolic-ref","--quiet","--short","HEAD"},context.cancellation,false);
                owned[name]=record;state["owned"]=owned;save(state);
                std::vector<std::string> arguments{"worktree","add"};if(!options.sparsePaths.empty())arguments.push_back("--no-checkout");arguments.insert(arguments.end(),{"-b",branch,path,commit});
                git(repo,arguments,context.cancellation);
                record["gitDirectory"]=canonical(gitText(path,{"rev-parse","--path-format=absolute","--git-dir"},context.cancellation));
                owned[name]=record;state["owned"]=owned;save(state);
                if(!options.sparsePaths.empty()){
                    std::vector<std::string> sparse{"sparse-checkout","set","--cone","--"};sparse.append_range(options.sparsePaths);git(path,sparse,context.cancellation);git(path,{"checkout","HEAD"},context.cancellation);record["usedSparsePaths"]=true;
                }
            }
            } catch(...) {
                // Partial Git or host-hook work is retained for inspection; never
                // guess that it is safe to delete files after a failed operation.
                record["phase"]="failed";owned[name]=record;state["owned"]=owned;state["active"]="";save(state);throw;
            }
            record["phase"]="active";
        }
        owned[name]=record;state["owned"]=owned;state["active"]=name;save(state);
        ii::json::Object data{{"worktreePath",record["worktreePath"]},{"originalCwd",record["originalCwd"]},{"revision",state["revision"]},{"message","Session entered its owned worktree."}};
        for(const auto& key:{"worktreeBranch","originalHeadCommit","hookBased","usedSparsePaths"})if(record.contains(key))data[key]=record[key];
        return {data["message"].text(),data};
    }
    ToolResult exit(const ii::json::Object& args,const ToolContext& context,std::int64_t expected=-1,const std::string& fingerprint={})const{
        input(args,false);context.cancellation.throwIfCancelled();auto guard=lock(context.sessionId);auto state=load(context.sessionId);
        require(expected<0||state["revision"].integer()==expected,"Worktree state changed after permission preview",ErrorCode::ModelInUse);
        const auto name=state["active"].text();require(!name.empty(),"No active worktree belongs to this session",ErrorCode::NotFound);
        auto owned=state["owned"].object();auto record=owned[name].object();
        const auto cwd=origin(context);require(record["sessionId"]==context.sessionId&&(cwd==record["originalCwd"]||cwd==record["worktreePath"]),"Worktree belongs to another owner or workspace",ErrorCode::Unauthorized);
        const auto original=record["originalCwd"].text();require(canonical(original)==original,"Original working directory is unavailable",ErrorCode::StorageFailure);
        const bool remove=args["action"]=="remove",discard=args["discard_changes"].flag();
        const auto summary=remove?changes(record,context):ii::json::Object{};
        if(remove)require(fingerprint.empty()||summary["changeFingerprint"].text()==fingerprint,"Worktree contents changed after permission preview",ErrorCode::ModelInUse);
        ii::json::Object data{{"action",args["action"]},{"originalCwd",original},{"worktreePath",record["worktreePath"]},{"worktreeBranch",record["worktreeBranch"]}};
        if(remove){
            require(discard||(summary["changesKnown"].flag()&&summary["changedFiles"].int32()==0&&summary["commits"].integer()==0),
                "Worktree has changes, new commits or unknown state; use keep or explicitly discard_changes",ErrorCode::ModelInUse);
            const auto path=record["worktreePath"].text();
            if(record["hookBased"].flag()){require(bool(options.remove),"No host WorktreeRemove adapter is configured",ErrorCode::RuntimeUnavailable);options.remove(path,context);require(!iiFileProvider::fsio::PathInfo(path).exists(),"WorktreeRemove adapter did not remove its directory",ErrorCode::StorageFailure);}
            else{
                std::vector<std::string> arguments{"worktree","remove"};if(discard)arguments.push_back("--force");arguments.push_back(path);git(record["repoRoot"].text(),arguments,context.cancellation);
                record["phase"]="branch_retained";owned[name]=record;state["owned"]=owned;state["active"]="";save(state);
                git(record["repoRoot"].text(),{"update-ref","--no-deref","-d","refs/heads/"+record["worktreeBranch"].text(),summary["headCommit"].text()},context.cancellation);
            }
            data["discardedFiles"]=summary["changedFiles"];data["discardedCommits"]=summary["commits"];owned.erase(name);
        }else{record["phase"]="kept";owned[name]=record;}
        state["owned"]=owned;state["active"]="";save(state);data["revision"]=state["revision"];
        data["message"]=remove?"Removed the owned worktree and returned to the original directory.":"Returned to the original directory; the worktree and branch are preserved.";
        return {data["message"].text(),data};
    }
};
Worktrees::Worktrees(std::string directory,WorktreeOptions options):d(std::make_shared<Impl>(std::move(directory),std::move(options))){}
Worktrees::~Worktrees()=default;
WorktreeView Worktrees::view(const ToolContext& context)const{
    const auto value=d->status(context,false);return {value["originalCwd"].text(d->origin(context)),value["workingDirectory"].text(),std::uint64_t(value["revision"].integer()),value};
}
ii::json::Object Worktrees::status(const ToolContext& context)const{return d->status(context);}
ToolResult Worktrees::enter(const ii::json::Object& args,const ToolContext& context)const{return d->enter(args,context);}
ToolResult Worktrees::exit(const ii::json::Object& args,const ToolContext& context)const{return d->exit(args,context);}
Tool Worktrees::enterTool(bool deferred)const{
    Tool tool;tool.definition=definition(true,deferred);auto state=d;tool.validate=[](const ii::json::Object& args,const ToolContext&){input(args,true);};
    tool.execute=[state](const ii::json::Object& args,const ToolContext& context){return state->enter(args,context);};
    tool.prepare=[state,base=tool.definition](const ii::json::Object& args,const ToolContext& context){input(args,true);auto chosen=args;if(!chosen.contains("name"))chosen["name"]="session-"+iiLocalLLM::detail::requestId().substr(0,12);
        const auto data=state->load(context.sessionId);const auto cwd=state->origin(context);auto prepared=base;prepared.metadata["worktree_name"]=chosen["name"];
        prepared.metadata["worktree_revision"]=data["revision"];prepared.metadata["original_directory"]=cwd;
        return PreparedTool{prepared,[state,chosen,context,revision=data["revision"].integer(),cwd]{return state->enter(chosen,context,revision,cwd);}};};return tool;
}
Tool Worktrees::exitTool(bool deferred)const{
    Tool tool;tool.definition=definition(false,deferred);auto state=d;tool.validate=[](const ii::json::Object& args,const ToolContext&){input(args,false);};
    tool.execute=[state](const ii::json::Object& args,const ToolContext& context){return state->exit(args,context);};
    tool.prepare=[state,base=tool.definition](const ii::json::Object& args,const ToolContext& context){input(args,false);const auto data=state->status(context);require(data["active"].flag(),"No active worktree belongs to this session",ErrorCode::NotFound);
        if(args["action"]=="remove"&&!data["hookBased"].flag())require(data["changesKnown"].flag()&&!data["changeFingerprint"].text().empty(),"Cannot prepare worktree removal without a complete Git change snapshot",ErrorCode::ModelInUse);
        auto prepared=base;
        prepared.metadata["worktree_preview"]=data;prepared.metadata["destructive"]=args["action"]=="remove";
        return PreparedTool{prepared,[state,args,context,revision=data["revision"].integer(),fingerprint=data["changeFingerprint"].text()]{return state->exit(args,context,revision,fingerprint);}};};return tool;
}
WorktreeOptions worktreeOptionsFromJson(const ii::json::Object& config) {
    keys(config,{"directory","base_ref","fetch_missing_base","sparse_paths","command_timeout_ms"});WorktreeOptions result;result.enabled=true;
    for(const auto& key:{"directory","base_ref"})if(config.contains(key))require(config[key].is_text()&&!config[key].text().contains('\0'),"Invalid worktree configuration string");
    result.directory=config["directory"].text();result.baseRef=config["base_ref"].text();
    require(result.directory.empty()||iiFileProvider::fsio::path(result.directory).is_absolute(),"Worktree directory must be absolute");
    if(config.contains("fetch_missing_base")){require(config["fetch_missing_base"].is_boolean(),"fetch_missing_base must be boolean");result.fetchMissingBase=config["fetch_missing_base"].flag();}
    if(config.contains("sparse_paths")){require(config["sparse_paths"].is_array()&&config["sparse_paths"].array().size()<=128,"Invalid sparse_paths");
        for(const auto& path:config["sparse_paths"].array()){require(path.is_text()&&!path.text().empty()&&iiFileProvider::fsio::path(path.text()).is_relative()&&!std::ranges::contains(ii::core::split_fields(path.text(), '/'), "..")&&!path.text().contains('\0'),"Invalid sparse path");result.sparsePaths.push_back(path.text());}}
    if(config.contains("command_timeout_ms")){const auto value=config["command_timeout_ms"];require(value.is_number()&&value.integer()==value.number()&&value.integer()>=100&&value.integer()<=600000,"Invalid Git timeout");result.commandTimeoutMs=value.int32();}
    return result;
}

}
