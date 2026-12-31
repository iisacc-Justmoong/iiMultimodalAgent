#include <iiSDKCore/Core/Text/Utf8.h>
#include <iiSDKCore/Process/Process.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <vector>
#include <map>
#include <memory>
#include <AgentFiles.h>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Tools.h>
#include <iiMultimodalAgent/agent/ShellTasks.h>
#include <iiMultimodalAgent/agent/ShellProcess.h>
#include <iiMultimodalAgent/agent/PermissionRulesInternal.h>
#include <iiMultimodalAgent/agent/Notebook.h>
#include <mutex>
#include <algorithm>

namespace iiMultimodalAgent::agent {
namespace {
constexpr std::ptrdiff_t maxFileBytes = 1024 * 1024;
void require(bool ok, const std::string& message) { if (!ok) throw Error(ErrorCode::InvalidArgument, message); }
ii::json::Object stringSchema() { return {{"type", "string"}}; }
ii::json::Object integerSchema(int minimum, int maximum) { return {{"type", "integer"}, {"minimum", minimum}, {"maximum", maximum}}; }
ii::json::Object inputSchema(ii::json::Object properties, ii::json::Array required) {
    return {{"type", "object"}, {"properties", properties}, {"required", required}, {"additionalProperties", false}};
}
agent_text::Pattern globExpression(const std::string& pattern) {
    require(pattern.size()<=4096&&!pattern.contains('\0'),"Invalid glob pattern");
    const auto parts=ii::core::split_fields(pattern, '/');std::string expression;
    for(std::ptrdiff_t i=0;i<parts.size();++i) {
        const bool last=i+1==parts.size();
        if(parts[i]=="**")expression+=last?"[\\s\\S]*":"(?:[^/]+/)*";
        else {
            expression+=agent_text::wildcard(parts[i],false);
            if(!last)expression+='/';
        }
    }
    return agent_text::Pattern(agent_text::anchor(expression));
}
std::string readFile(const std::string& path) {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);
    if (!agent_files::openRead(file,filePathForIO)) throw Error(ErrorCode::StorageFailure, "Cannot read file: " + path);
    const auto bytes = agent_files::read(file,maxFileBytes + 1);
    if (bytes.size() > maxFileBytes) throw Error(ErrorCode::ResourceLimit, "Text file exceeds 1 MiB");
    return bytes;
}
std::string decode(const std::string& bytes) {
    std::string text = bytes;const bool utf8Invalid=!ii::core::valid_utf8(text);
    require(!utf8Invalid, "File is not valid UTF-8 text"); return text;
}
bool inside(const std::string& path, const std::string& root) {
    if(root.empty())return false;
#ifdef _WIN32
    const auto name=agent_text::fold(path),base=agent_text::fold(root);
#else
    const auto& name=path;const auto& base=root;
#endif
    return name==base||name.starts_with(base.ends_with('/')?base:base+'/');
}
class Workspace {
public:
    std::string root;
    std::vector<std::string> privatePaths;
    std::shared_ptr<ShellTasks> shells;
    struct ReadState { std::string digest; bool complete; };
    std::mutex mutex;
    std::map<std::string, ReadState> reads;
    std::map<std::string,std::map<std::string,ReadState>> forkReads;
    std::map<std::string,ReadState>& observations(const ToolContext& c) {
        auto it=forkReads.find(c.sessionId);return it==forkReads.end()?reads:it->second;
    }
    const std::map<std::string,ReadState>& observations(const ToolContext& c)const {
        auto it=forkReads.find(c.sessionId);return it==forkReads.cend()?reads:it->second;
    }
    std::string rootFor(const ToolContext& context) const {
        if(context.workingDirectory.empty())return root;
        const auto active=iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical();
        require(!active.empty()&&(active==root||iiFileProvider::fsio::PathInfo(context.originalWorkingDirectory).canonical()==root),"Tool registry belongs to a different workspace");
        return active;
    }
    bool isPrivate(const std::string& path,const ToolContext& context) const {
        if(inside(path,context.plansDirectory))return true;
        for(const auto& denied:context.protectedPaths)
            if(inside(path,denied)||inside(path,iiFileProvider::fsio::PathInfo(denied).canonical()))return true;
        return std::any_of(privatePaths.cbegin(),privatePaths.cend(),[&](const auto& denied) {
            const auto active=rootFor(context);const auto rebound=inside(denied,root)?iiFileProvider::fsio::PathInfo(active).join(iiFileProvider::fsio::PathInfo(root).relative(denied)):denied;
            return inside(path,denied)||inside(path,iiFileProvider::fsio::PathInfo(denied).canonical())||inside(path,rebound)||inside(path,iiFileProvider::fsio::PathInfo(rebound).canonical());
        });
    }
    ii::json::Object contextPaths(const std::string& path,const ToolContext& context) const {
        return inside(path,rootFor(context))?ii::json::Object{{"iilocal.context_paths",ii::json::Array{path}}}:ii::json::Object{};
    }
    std::string key(const ToolContext& c, const std::string& path) const { return c.sessionId + '\0' + std::to_string(c.contextRevision) + '\0' + std::to_string(c.workspaceRevision) + '\0' + path; }
    std::string resolve(std::string path, const ToolContext& c, bool write = false) const {
        const auto root=rootFor(c);
        require(!path.empty() && !path.contains('\0'), "A nonempty path is required");
        if (iiFileProvider::fsio::path(path).is_relative()) path = iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(root).join(path)).absolute();
        path = iiFileProvider::fsio::text(iiFileProvider::fsio::path(path).lexically_normal());
        iiFileProvider::fsio::PathInfo info(path);
        std::string canonical;
        if (info.exists()) canonical = info.canonical();
        else {
            require(!info.linked(), "Broken symlinks are not writable");
            std::vector<std::string> tail;
            auto ancestor = info;
            while (!ancestor.exists()) {
                require(!ancestor.linked(), "Broken ancestor symlink");
                tail.insert(tail.begin(), ancestor.name());
                const auto parent = ancestor.parent();
                require(parent != ancestor.absolute(), "Cannot resolve path ancestor");
                ancestor = iiFileProvider::fsio::PathInfo(parent);
            }
            canonical = iiFileProvider::fsio::PathInfo(ancestor.canonical()).join(ii::core::join_fields(tail, '/'));
        }
        const auto artifactRoot=c.artifactsDirectory.empty()?std::string():iiFileProvider::fsio::PathInfo(c.artifactsDirectory).absolute();
        const auto canonicalArtifacts=artifactRoot.empty()?std::string():iiFileProvider::fsio::PathInfo(artifactRoot).canonical();
        const bool planArea=inside(path,c.plansDirectory)||inside(canonical,c.plansDirectory);
        const bool ownPlan=!c.planFilePath.empty()&&path==c.planFilePath&&canonical==c.planFilePath;
        if(planArea) {
            require(ownPlan,"Only this session's exact plan file is accessible");
            require(!write||c.planModeActive,"An approved plan is read-only; enter plan mode to revise it");
            require(!info.linked(),"Plan file must not be a symlink");return canonical;
        }
        if(write)require(!inside(path,artifactRoot)&&!inside(canonical,canonicalArtifacts),"Tool artifacts are read-only to workspace tools");
        const auto artifacts = write ? std::string() : canonicalArtifacts;
        if (shells && shells->containsStatePath(canonical)) {
            require(!write && shells->ownsOutput(c.sessionId, canonical), "Shell state is private; only this session's output files can be read");
            return canonical;
        }
        const bool ownArtifact=inside(canonical,artifacts);
        require((!isPrivate(path,c)&&!isPrivate(canonical,c))||ownArtifact,"Host-private path is inaccessible to workspace tools");
        auto covered=[&](const std::string& value) {return inside(value,root)||std::any_of(c.workingDirectories.cbegin(),c.workingDirectories.cend(),[&](const auto& directory){return inside(value,directory);});};
        require((covered(path)&&covered(canonical))||ownArtifact, "Path is outside the configured working directories");
        if (write) require(canonical != root&&!std::ranges::contains(c.workingDirectories, canonical), "Cannot replace a working directory root");
        return canonical;
    }
    void remember(const ToolContext& c, const std::string& path, const std::string& bytes, bool complete = true) {
        auto& reads=observations(c);
        const auto id = key(c, path);
        if (reads.size() >= 256 && !reads.contains(id)) reads.erase(reads.begin());
        reads[id]={ii::core::decode_hex(iiFileProvider::native::sha256(bytes)).value(),complete};
    }
    std::string writable(const ToolContext& c, const std::string& path) const {
        const auto& reads=observations(c);
        const auto found = reads.find(key(c, path));
        require(found != reads.cend() && found->second.complete, "Read the complete file before changing it");
        const auto bytes = readFile(path);
        require(ii::core::decode_hex(iiFileProvider::native::sha256(bytes)).value() == found->second.digest, "File changed after it was read; read it again");
        return bytes;
    }
    std::string artifact(const ToolContext& c,const std::string& bytes,const std::string& extension) const {
        if(c.artifactsDirectory.empty())return {};
        require(iiFileProvider::fsio::ensureDirectory(c.artifactsDirectory),"Cannot create backup directory");
        const auto path=iiFileProvider::fsio::PathInfo(c.artifactsDirectory).join(uuid()+'.'+extension);iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(path);
        if(!agent_files::stage(file,filePathForSave)||agent_files::write(file.device(),bytes)!=bytes.size()||!file.commit().succeeded)
            throw Error(ErrorCode::StorageFailure,"Cannot save file edit artifact");
        return path;
    }
    std::string write(const ToolContext& c, const std::string& path, const std::string& bytes, const std::optional<std::string>& before) {
        require(bytes.size() <= maxFileBytes, "Text output exceeds 1 MiB");
        if(path==c.planFilePath)require(bytes.size()<=c.maxPlanBytes&&!bytes.contains('\0'),"Plan text exceeds its byte limit or contains NUL");
        std::string backup;
        if(before)backup=artifact(c,*before,"before");
        require(iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent()), "Cannot create parent directory");
        require(resolve(path, c, true) == path, "File path changed before writing");
        if (before) require(readFile(path) == *before, "File changed before writing");
        else require(!iiFileProvider::fsio::PathInfo(path).exists(), "File appeared before writing; read it first");
        if(c.beforeFileWrite&&path!=c.planFilePath)c.beforeFileWrite(path,before,c);
        require(resolve(path,c,true)==path,"File path changed while checkpointing");
        if(before)require(readFile(path)==*before,"File changed while checkpointing");
        else require(!iiFileProvider::fsio::PathInfo(path).exists(),"File appeared while checkpointing");
        iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(path);
        if (!agent_files::stage(file,filePathForSave) || agent_files::write(file.device(),bytes) != bytes.size() || !file.commit().succeeded)
            throw Error(ErrorCode::StorageFailure, "Cannot write file: " + path);
        remember(c, path, bytes); return backup;
    }
    static std::string uuid() { return iiLocalLLM::detail::requestId(); }
};
void preparePath(Tool& tool, const std::shared_ptr<Workspace>& workspace, bool write,std::string defaultPath={},std::string pathKey="path") {
    tool.prepare = [workspace, write, defaultPath, pathKey, definition = tool.definition, execute = tool.execute](const ii::json::Object& args, const ToolContext& context) {
        std::string path;
        { std::lock_guard lock(workspace->mutex); path = workspace->resolve(args[pathKey].text(defaultPath), context, write); }
        auto preview = definition; preview.metadata["canonical_path"] = path;
        return PreparedTool{std::move(preview), [workspace, write, defaultPath, pathKey, execute, args, context, path] {
            {
                std::lock_guard lock(workspace->mutex);
                require(workspace->resolve(args[pathKey].text(defaultPath), context, write) == path
                    && workspace->resolve(path, context, write) == path, "File permission target changed before execution");
            }
            auto frozen = args; frozen[pathKey] = path;
            return execute(frozen, context);
        }};
    };
}
}
void registerWorkspaceTools(ToolRegistry& registry, const std::string& workspaceRoot) {
    registerWorkspaceTools(registry, workspaceRoot, {});
}
void registerWorkspaceTools(ToolRegistry& registry, const std::string& workspaceRoot, std::shared_ptr<ShellTasks> shells) {
    registerWorkspaceTools(registry,workspaceRoot,std::move(shells),{});
}
void registerWorkspaceTools(ToolRegistry& registry, const std::string& workspaceRoot, std::shared_ptr<ShellTasks> shells,const std::vector<std::string>& privatePaths) {
    auto workspace = std::make_shared<Workspace>(); workspace->root = iiFileProvider::fsio::PathInfo(workspaceRoot).canonical();
    require(!workspace->root.empty() && iiFileProvider::fsio::PathInfo(workspace->root).directory(), "Workspace must be an existing directory");
    require(!shells || shells->workspace() == workspace->root, "Shell manager belongs to a different workspace");
    workspace->shells = shells;
    require(privatePaths.size()<=128,"Too many host-private paths");
    for(const auto& path:privatePaths) {
        require(!path.empty()&&!path.contains('\0')&&path.size()<=4096,"Invalid host-private path");
        workspace->privatePaths.push_back(iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(path).absolute()).lexically_normal()));
        const auto canonical=iiFileProvider::fsio::PathInfo(path).canonical();if(!canonical.empty())workspace->privatePaths.push_back(canonical);
    }
    agent_text::unique(workspace->privatePaths);
    Tool read;
    read.definition = {"Read", "Read a UTF-8 file (up to 1 MiB). Read the full file before editing it.",
        inputSchema({{"path", stringSchema()}, {"offset", integerSchema(1, 1000000)}, {"limit", integerSchema(1, 20000)}}, {"path"}), {}, true, true};
    read.execute = [workspace](const ii::json::Object& a, const ToolContext& c) {
        c.cancellation.throwIfCancelled();
        std::lock_guard lock(workspace->mutex);
        const auto path = workspace->resolve(a["path"].text(), c);
        const auto bytes = readFile(path); const auto text = decode(bytes); const auto lines = ii::core::split_fields(text, '\n');
        const auto sha=std::string(iiFileProvider::native::sha256(bytes));
        require(c.expectedReadSha256.empty()||c.expectedReadSha256==sha,"File changed before it could be read");
        require(c.maxReadBytes>=1&&c.maxReadBytes<=maxFileBytes,"Invalid host read byte limit");
        const int offset = a["offset"].int32(1), limit = a["limit"].int32(2000);
        std::vector<std::string> output;
        for (std::ptrdiff_t n = offset - 1; n < lines.size() && n < std::ptrdiff_t(offset - 1) + limit; ++n) output.push_back(lines[n]);
        auto excerpt=ii::core::join_fields(output, '\n');const bool byteTruncated=excerpt.size()>c.maxReadBytes;
        if(byteTruncated) {
            excerpt=agent_text::prefix(excerpt,c.maxReadBytes);
            for(;;) {const std::string decoded=excerpt;const bool decoderInvalid=!ii::core::valid_utf8(decoded);if(!decoderInvalid)break;excerpt.erase(excerpt.size()-(1));}
        }
        const bool complete = offset == 1 && limit >= lines.size()&&!byteTruncated;
        workspace->remember(c, path, bytes, complete);
        return ToolResult{std::string(excerpt), {{"path", path}, {"offset", offset}, {"lines", byteTruncated?(excerpt.empty()?0:std::ranges::count(excerpt,'\n')+1):output.size()}, {"complete", complete},
            {"sha256",sha},{"truncated",!complete},{"bytes",excerpt.size()}}, false, {}, workspace->contextPaths(path,c)};
    }; read.definition.metadata = {{"source", "builtin.workspace"}}; preparePath(read, workspace, false);
    read.captureReadState=[workspace](const ToolContext& parent) {
        std::map<std::string,Workspace::ReadState> observations;const auto prefix=workspace->key(parent,{});
        {std::lock_guard lock(workspace->mutex);const auto& source=workspace->observations(parent);for(auto it=source.cbegin();it!=source.cend();++it)
            if(it->first.starts_with(prefix))observations.insert_or_assign(it->first.substr(prefix.size()),it->second);}
        return [workspace,observations](const ToolContext& child) {
            std::lock_guard lock(workspace->mutex);
            // Rebinding the same memory router may reach this native owner
            // twice. Install its first frozen copy once for this unique job ID.
            if(workspace->forkReads.contains(child.sessionId))return;
            require(workspace->forkReads.size()<64,"Native read-state fork capacity exhausted");
            auto& reads=workspace->forkReads[child.sessionId];
            for(auto it=observations.cbegin();it!=observations.cend();++it) {
                const auto id=workspace->key(child,it->first);
                reads.insert_or_assign(id,it->second);
            }
        };
    };
    read.clearReadState=[workspace](const ToolContext& context) {
        std::lock_guard lock(workspace->mutex);const auto prefix=context.sessionId+'\0';
        workspace->forkReads.erase(context.sessionId);
        for(auto it=workspace->reads.begin();it!=workspace->reads.end();)if(it->first.starts_with(prefix))it=workspace->reads.erase(it);else ++it;
    };
    registry.add(std::move(read));
    Tool write;
    write.definition = {"Write", "Write a UTF-8 file. Existing files must have been read completely and remain unchanged.",
        inputSchema({{"path", stringSchema()}, {"content", stringSchema()}}, {"path", "content"}), {}, false, false, true};
    write.execute = [workspace](const ii::json::Object& a, const ToolContext& c) {
        c.cancellation.throwIfCancelled(); std::lock_guard lock(workspace->mutex);
        const auto path = workspace->resolve(a["path"].text(), c, true);
        std::optional<std::string> before;
        if (iiFileProvider::fsio::PathInfo(path).exists()) before = workspace->writable(c, path);
        const auto backup = workspace->write(c, path, a["content"].text(), before);
        return ToolResult{"Wrote " + path, {{"path", path}, {"backup_path", backup},
            {"sha256",std::string(iiFileProvider::native::sha256(a["content"].text()))}}, false, {}, workspace->contextPaths(path,c)};
    }; write.definition.metadata = {{"source", "builtin.workspace"}}; preparePath(write, workspace, true); registry.add(std::move(write));
    Tool edit;
    edit.definition = {"Edit", "Replace exact text in a previously read UTF-8 file. Multiple matches require replace_all=true.",
        inputSchema({{"path", stringSchema()}, {"old_string", ii::json::Object{{"type", "string"}, {"minLength", 1}}},
            {"new_string", stringSchema()}, {"replace_all", ii::json::Object{{"type", "boolean"}}}}, {"path", "old_string", "new_string"}), {}, false, false, true};
    edit.execute = [workspace](const ii::json::Object& a, const ToolContext& c) {
        c.cancellation.throwIfCancelled(); std::lock_guard lock(workspace->mutex);
        const auto path = workspace->resolve(a["path"].text(), c, true);
        const auto before = workspace->writable(c, path); auto text = decode(before);
        const auto old = a["old_string"].text(), replacement = a["new_string"].text();
        require(!old.empty(),"old_string cannot be empty");
        std::size_t matches=0;
        for(auto at=text.find(old);at!=std::string::npos;at=text.find(old,at+old.size()))++matches;
        require(matches > 0, "old_string was not found"); require(matches == 1 || a["replace_all"].flag(), "Multiple matches require replace_all=true");
        agent_text::substitute(text,old,replacement);
        const auto backup = workspace->write(c, path, text, before);
        return ToolResult{"Edited " + path, {{"path", path}, {"replacements", matches}, {"backup_path", backup},
            {"sha256",std::string(iiFileProvider::native::sha256(text))}}, false, {}, workspace->contextPaths(path,c)};
    }; edit.definition.metadata = {{"source", "builtin.workspace"}}; preparePath(edit, workspace, true); registry.add(std::move(edit));
    Tool remove;
    remove.definition = {"Delete", "Delete a previously read, unchanged UTF-8 file.",
        inputSchema({{"path", stringSchema()}}, {"path"}), {}, false, false, true};
    remove.execute = [workspace](const ii::json::Object& a, const ToolContext& c) {
        c.cancellation.throwIfCancelled(); std::lock_guard lock(workspace->mutex);
        const auto path=workspace->resolve(a["path"].text(),c,true);
        require(iiFileProvider::fsio::PathInfo(path).regular() && path!=c.planFilePath,"Only regular workspace files can be deleted");
        const auto before=workspace->writable(c,path);
        const auto backup=workspace->artifact(c,before,"before");
        if(c.beforeFileWrite)c.beforeFileWrite(path,before,c);
        require(workspace->resolve(path,c,true)==path && readFile(path)==before,"File changed before deletion");
        c.cancellation.throwIfCancelled();
        if(!iiFileProvider::fsio::removeFile(path))throw Error(ErrorCode::StorageFailure,"Cannot delete file: "+path);
        workspace->observations(c).erase(workspace->key(c,path));
        return ToolResult{"Deleted "+path,{{"path",path},{"backup_path",backup}}};
    };
    remove.definition.metadata={{"source","builtin.workspace"}};
    preparePath(remove,workspace,true);registry.add(std::move(remove));
    Tool notebook;
    notebook.definition={"NotebookEdit","Edit an observed Jupyter notebook cell. Read the complete notebook first. Actual cell IDs take precedence over zero-based cell-N selectors. Insert after cell_id, or at the beginning if omitted. Replacing code clears execution results; cells are never executed. Paths resolve in the current working directory.",
        inputSchema({{"notebook_path",stringSchema()},
            {"new_source",ii::json::Object{{"type","string"},{"description","The actual decoded cell source, not a JSON string literal. When Read returns notebook JSON, decode the source field before editing. Do not copy the notebook JSON's escaping into the source characters. The tool stores this string exactly as supplied."}}},
            {"cell_id",stringSchema()},
            {"cell_type",ii::json::Object{{"type","string"},{"enum",ii::json::Array{"code","markdown"}}}},
            {"edit_mode",ii::json::Object{{"type","string"},{"enum",ii::json::Array{"replace","insert","delete"}}}}},{"notebook_path","new_source"}),{},false,false,true,true};
    notebook.validate=[](const ii::json::Object& args,const ToolContext&){validateNotebookEditArguments(args);};
    notebook.execute=[workspace](const ii::json::Object& args,const ToolContext& context) {
        context.cancellation.throwIfCancelled();std::lock_guard lock(workspace->mutex);
        const auto path=workspace->resolve(args["notebook_path"].text(),context,true);const auto before=workspace->writable(context,path);
        const auto edited=editNotebook(before,args,context.cancellation);auto data=edited.metadata;
        const bool inlineFiles=before.size()+edited.content.size()<=32768;
        const auto snapshot=inlineFiles?std::string():workspace->artifact(context,edited.content,"ipynb");
        const auto backup=workspace->write(context,path,edited.content,before);
        data["notebook_path"]=path;data["backup_path"]=backup;
        data["original_sha256"]=std::string(iiFileProvider::native::sha256(before));
        data["sha256"]=std::string(iiFileProvider::native::sha256(edited.content));
        data["files_inlined"]=inlineFiles;data["updated_file_path"]=snapshot;
        if(inlineFiles){data["original_file"]=decode(before);data["updated_file"]=decode(edited.content);}
        return ToolResult{"Notebook cell "+data["cell_id"].text()+": "+data["edit_mode"].text()+" completed.",data,false,{},workspace->contextPaths(path,context)};
    };
    notebook.definition.metadata={{"source","builtin.workspace"},{"search_hint","edit Jupyter notebook cells ipynb"}};
    preparePath(notebook,workspace,true,{},"notebook_path");registry.add(std::move(notebook));
    Tool glob;
    glob.definition = {"Glob", "List matching file paths relative to path (default: workspace). A ** path component matches zero or more directory levels; * and ? stay within one component. path must be an authorized working directory. Up to 1000 results and 10000 scanned files.",
        inputSchema({{"pattern", stringSchema()},{"path",stringSchema()}}, {"pattern"}), {}, true, true};
    glob.execute = [workspace](const ii::json::Object& a, const ToolContext& c) {
        const auto root=workspace->resolve(a["path"].text("."),c);require(iiFileProvider::fsio::PathInfo(root).directory(),"Glob path must be a directory");
        const auto regex = globExpression(a["pattern"].text());
        require(regex.isValid(), "Invalid glob pattern"); std::vector<std::string> paths;
        agent_files::DirectoryWalk iterator(root,{.kind=iiFileProvider::fsio::Listing::Kind::files, .rejectLinks=true},true);int visited=0;
        while (iterator.hasNext() && paths.size() < 1000 && visited++<10000) {
            c.cancellation.throwIfCancelled(); const auto path = iterator.next(); const auto relative = iiFileProvider::fsio::PathInfo(root).relative(path);
            if(workspace->isPrivate(path,c)||(workspace->shells&&workspace->shells->containsStatePath(path)))continue;
            try { workspace->resolve(path,c); } catch(const Error&) { continue; }
            if (regex.search(relative).matched()) paths.push_back(relative);
        }
        std::ranges::sort(paths); ii::json::Array values; for (const auto& path : paths) values.push_back(path);
        return ToolResult{ii::core::join_fields(paths, '\n'), {{"paths", values}, {"truncated", iterator.hasNext()},{"root",root}}};
    }; glob.definition.metadata = {{"source", "builtin.workspace"}}; preparePath(glob,workspace,false,".");registry.add(std::move(glob));
    Tool grep;
    grep.definition = {"Grep", "Search a regular expression in UTF-8 workspace files (up to 100 matches, 1 MiB per file).",
        inputSchema({{"pattern", stringSchema()}, {"path", stringSchema()}}, {"pattern"}), {}, true, true};
    grep.execute = [workspace](const ii::json::Object& a, const ToolContext& c) {
        agent_text::Pattern regex(a["pattern"].text()); require(regex.isValid(), "Invalid regular expression");
        const auto root = workspace->resolve(a["path"].text("."), c);
        std::vector<std::string> files;
        if (iiFileProvider::fsio::PathInfo(root).regular()) files.push_back(root);
        else { agent_files::DirectoryWalk iterator(root,{.kind=iiFileProvider::fsio::Listing::Kind::files, .rejectLinks=true},true);
            while (iterator.hasNext() && files.size() < 10000) { c.cancellation.throwIfCancelled(); files.push_back(iterator.next()); } }
        std::vector<std::string> matches; ii::json::Array values;
        for (const auto& path : files) {
            c.cancellation.throwIfCancelled();
            if(workspace->isPrivate(path,c)||(workspace->shells&&workspace->shells->containsStatePath(path)))continue;
            try { workspace->resolve(path,c); } catch(const Error&) { continue; }
            if (iiFileProvider::fsio::PathInfo(path).bytes() > maxFileBytes) continue;
            std::string text; try { text = decode(readFile(path)); } catch (const Error&) { continue; }
            const auto lines = ii::core::split_fields(text, '\n');
            for (std::ptrdiff_t n = 0; n < lines.size() && matches.size() < 100; ++n) if (regex.search(lines[n]).matched()) {
                const auto relative = iiFileProvider::fsio::PathInfo(workspace->rootFor(c)).relative(path);
                matches.push_back(relative + ':' + std::to_string(n + 1) + ':' + lines[n]);
                values.push_back(ii::json::Object{{"path", relative}, {"line", n + 1}, {"text", lines[n]}});
            }
            if (matches.size() >= 100) break;
        }
        return ToolResult{ii::core::join_fields(matches, '\n'), {{"matches", values}, {"limit_reached", matches.size() >= 100}}};
    }; grep.definition.metadata = {{"source", "builtin.workspace"}}; preparePath(grep,workspace,false,".");registry.add(std::move(grep));
    Tool shell;
    shell.definition = {"Bash", "Execute a shell command in the workspace; this requires tool permission and is not an OS sandbox.",
        inputSchema({{"command", ii::json::Object{{"type", "string"}, {"minLength", 1}}}, {"timeout_ms", integerSchema(1, 600000)}}, {"command"})};
    shell.definition.metadata = {{"source", "builtin.shell"}};
    if (shells) {
        auto properties = shell.definition.inputSchema["properties"].object();
        properties["run_in_background"] = ii::json::Object{{"type", "boolean"}};
        properties["description"] = ii::json::Object{{"type", "string"}, {"maxLength", 1024}};
        properties["timeout_ms"] = integerSchema(1, 86400000);
        shell.definition.inputSchema["properties"] = properties;
        shell.definition.description += " run_in_background=true returns a task ID and output file; use TaskOutput or TaskStop later. Foreground timeout_ms is at most 600000, background at most the host limit.";
    }
    shell.execute = [workspace](const ii::json::Object& a, const ToolContext& c) {
        workspace->resolve(".", c);
        ii::process::Environment environment;
        if(c.readOnlyShell) {
            auto scope=c;scope.protectedPaths.append_range(workspace->privatePaths);
            require(detail::readOnlyShell(a,scope),"Shell command is outside the host's read-only scope");
            environment.insert_or_assign("PATH","/usr/bin:/bin");environment.insert_or_assign("LANG","C");environment.insert_or_assign("LC_ALL","C");
        }
        if (a["run_in_background"].flag()) {
            require(bool(workspace->shells), "Background shell execution is disabled");
            auto data = workspace->shells->start(c, a["command"].text(), a["description"].text(), a["timeout_ms"].int32(3600000));
            return ToolResult{std::string(ii::json::serialize(data)), data};
        }
        const int timeout = a["timeout_ms"].int32(30000); require(timeout <= 600000, "Foreground shell timeout exceeds 600000 ms");
        std::string output, errors;
        const auto value = detail::shellProcess(workspace->rootFor(c), a["command"].text(), timeout, c.cancellation, {}, [&](const std::string& bytes, bool error) {
            if (output.size() + errors.size() + bytes.size() > maxFileBytes) throw Error(ErrorCode::ResourceLimit, "Shell output exceeds 1 MiB");
            (error ? errors : output).append(bytes);
        },{},c.readOnlyShell?&environment:nullptr);
        const auto text = std::string(output) + (errors.empty() ? std::string() : "\n[stderr]\n" + std::string(errors));
        return ToolResult{text, {{"exit_code", value.code}, {"crashed", value.crashed}}, value.code != 0 || value.crashed};
    }; registry.add(std::move(shell));
    if (shells) registerShellTaskControls(registry, shells);
}
}
