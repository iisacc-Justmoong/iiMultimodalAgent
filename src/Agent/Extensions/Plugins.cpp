#include <iiFileProviderNativeDirectory.h>
#include <openssl/evp.h>
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdint>
#include <filesystem>
#include <AgentFiles.h>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/Plugins.h>
#include <iiMultimodalAgent/agent/ContextFile.h>
#include <iiMultimodalAgent/agent/Frontmatter.h>
#include <algorithm>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool ok, const std::string& text, ErrorCode code = ErrorCode::InvalidArgument) { if(!ok) throw Error(code,text); }
bool inside(const std::string& path, const std::string& root) { return path==root || path.starts_with(root+'/'); }
std::string identifier(const std::string& s) {
    static const agent_text::Pattern valid(R"(\A[A-Za-z0-9][A-Za-z0-9_.-]{0,63}\z)");
    require(valid.search(s).matched(),"Invalid local plugin identifier"); return s;
}
std::string digest(const std::string& bytes) { return std::string(iiFileProvider::native::sha256(bytes)); }
std::string field(const ii::json::Object& object, const std::string& key, int max, bool required = false) {
    if(!object.contains(key)){ require(!required,"Missing plugin field: "+key); return {}; }
    const auto value=object[key];
    require(value.is_text() && value.text().size()<=max && !value.text().contains('\0')
        && (!required || !ii::core::trim_ascii(value.text()).empty()),"Invalid plugin field: "+key);
    return value.text();
}
std::string boundedPath(const std::string& root,const std::string& relative,bool required=true) {
    require(!relative.empty() && relative.size()<=4096 && !relative.contains('\0')
        && !iiFileProvider::fsio::path(relative).is_absolute() && !relative.contains(':') && !relative.contains('\\')
        && !std::ranges::contains(ii::core::split_fields(relative, '/'), ".."),"Plugin paths must stay relative to their package");
    const iiFileProvider::fsio::PathInfo file(iiFileProvider::fsio::PathInfo(root).join(relative));
    if(!file.exists() && !file.linked()){require(!required,"Plugin component does not exist");return {};}
    const auto path=file.canonical();
    require(!file.linked() && !path.empty() && inside(path,root),"Plugin component escapes its package");
    return path;
}
void privateDirectory(const std::string& path) {
    require(!iiFileProvider::fsio::PathInfo(path).linked() && iiFileProvider::fsio::ensureDirectory(path),"Cannot create plugin directory",ErrorCode::StorageFailure);
    require(iiFileProvider::fsio::setMode(path,
                std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec),
        "Cannot make plugin directory private",ErrorCode::StorageFailure);
}
ii::json::Object jsonFile(const std::string& root,const std::string& path,const CancellationToken& token={}) {
    const auto bytes=detail::readContextFile(root,path,1024*1024,token);
    const auto doc=ii::json::read_document(bytes).value_or(ii::json::Item{});
    require(doc.is_object(),"Plugin configuration must be a JSON object");return doc.object();
}
// No symlinks/special files, recursive .git metadata, or inferred dependency downloads.
// Hash paths, entry types, executable bits and bytes with explicit framing.
std::string packageTree(const std::string& root,const PluginStoreOptions& options,const std::string& destination={},const CancellationToken& token={}) {
    std::int64_t total=0;int count=0;
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    require(hash&&EVP_DigestInit_ex(hash.get(),EVP_sha256(),nullptr)==1,"Cannot initialize plugin digest",ErrorCode::RuntimeFailure);
    auto frame=[&](std::string_view bytes){
        const auto size=std::to_string(bytes.size())+':';
        require(EVP_DigestUpdate(hash.get(),size.data(),size.size())==1&&EVP_DigestUpdate(hash.get(),bytes.data(),bytes.size())==1,
            "Cannot hash plugin frame",ErrorCode::RuntimeFailure);
    };
    std::function<void(const std::string&)> walk=[&](const std::string& relative){
        const iiFileProvider::fsio::PathInfo dir(iiFileProvider::fsio::PathInfo(root).join(relative));
        for(const auto& file:dir.children({.hidden=true})){
            token.throwIfCancelled(); if(file.name()==".git")continue;
            require(++count<=options.maxEntries,"Plugin package entry limit exceeded",ErrorCode::ResourceLimit);
            require(!file.linked() && (file.regular()||file.directory()),"Plugin package contains a symlink or special file");
            const auto path=file.canonical();require(!path.empty()&&inside(path,root),"Plugin package escapes its source");
            const auto name=relative.empty()?file.name():relative+'/'+file.name();
            require(name.size()<=4096 && !name.contains('\0'),"Plugin package path exceeds limit");
            frame(name);
            if(file.directory()){
                frame("directory");
                if(!destination.empty())privateDirectory(iiFileProvider::fsio::PathInfo(destination).join(name));
                walk(name);
            }else{
                const auto bytes=detail::readContextFile(root,path,options.maxFileBytes,token);
                total+=bytes.size();require(total<=options.maxPackageBytes,"Plugin package byte limit exceeded",ErrorCode::ResourceLimit);
                const bool executable=bool(file.permissions()&(std::filesystem::perms::owner_exec|std::filesystem::perms::group_exec|std::filesystem::perms::others_exec));
                frame(executable?"executable":"file");frame(bytes);
                if(!destination.empty()){
                    iiFileProvider::native::Device output(false); const auto outputPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(destination).join(name));
                    require(agent_files::openNew(output,outputPathForIO)
                        && output.setPermissions(std::filesystem::perms::owner_read|std::filesystem::perms::owner_write|(executable?std::filesystem::perms::owner_exec:std::filesystem::perms::none))
                        && agent_files::write(output,bytes)==bytes.size(),"Cannot cache plugin file",ErrorCode::StorageFailure);
                }
            }
        }
    };
    walk({});unsigned char digest[EVP_MAX_MD_SIZE];unsigned int length=0;
    require(EVP_DigestFinal_ex(hash.get(),digest,&length)==1,"Cannot finish plugin digest",ErrorCode::RuntimeFailure);
    return ii::core::encode_hex(std::string_view(reinterpret_cast<char*>(digest),length));
}
ii::json::Object readState(const PluginStoreOptions& options) {
    const auto path=iiFileProvider::fsio::PathInfo(options.directory).join("installed.json");
    if(!iiFileProvider::fsio::PathInfo(path).exists()&&!iiFileProvider::fsio::PathInfo(path).linked())return {};
    const auto state=jsonFile(options.directory,path);
    require(state["schema"]=="iisacc.plugins/1" && state["plugins"].is_object(),"Unsupported plugin state");
    const auto plugins=state["plugins"].object();require(plugins.size()<=options.maxPlugins,"Plugin count limit exceeded",ErrorCode::ResourceLimit);
    static const agent_text::Pattern sha(R"(\A[0-9a-f]{64}\z)");
    for(auto it=plugins.begin();it!=plugins.end();++it){
        identifier(it->first);require(it->second.is_object(),"Invalid installed plugin record");const auto item=it->second.object();
        require(item["enabled"].is_boolean() && item["sha256"].is_text() && sha.search(item["sha256"].text()).matched(),"Invalid installed plugin state");
        field(item,"version",128); // Paths are derived, never read from the state file.
    }
    return plugins;
}
void writeState(const PluginStoreOptions& options,const ii::json::Object& plugins) {
    iiFileProvider::native::AtomicSave file; const auto filePathForSave = iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(options.directory).join("installed.json"));
    const auto bytes=ii::json::serialize(ii::json::Object{{"schema","iisacc.plugins/1"},{"plugins",plugins}});
    require(agent_files::stage(file,filePathForSave)&&file.setPermissions(std::filesystem::perms::owner_read|std::filesystem::perms::owner_write)
        &&agent_files::write(file.device(),bytes)==bytes.size()&&file.commit().succeeded,"Cannot commit plugin state",ErrorCode::StorageFailure);
}
struct StoreLock {
    iiFileProvider::native::FileLease lock;
    explicit StoreLock(const std::string& root):lock(iiFileProvider::fsio::PathInfo(root).join("plugins.lock")){
        require(agent_files::acquireFor(lock,5000),"Plugin store is busy or inaccessible",ErrorCode::AlreadyExists);
    }
};
std::string cacheRoot(const PluginStoreOptions& options,const std::string& name,const std::string& hash){
    return iiFileProvider::fsio::PathInfo(options.directory).join("cache/"+name+'/'+hash);
}
struct Package {
    PluginInfo info;ii::json::Object manifest;
};
Package metadata(const std::string& root,const std::string& data,const CancellationToken& token) {
    Package p;p.info.root=root;p.info.dataDirectory=data;
    const auto manifest=boundedPath(root,".claude-plugin/plugin.json");
    p.manifest=jsonFile(root,manifest,token);p.info.name=identifier(field(p.manifest,"name",64,true));
    p.info.version=field(p.manifest,"version",128);p.info.description=field(p.manifest,"description",4096);
    const std::set<std::string> known{"name","version","description","author","homepage","repository","license","keywords",
        "commands","skills","agents","hooks","mcpServers","lspServers","dependencies"};
    for(auto i=p.manifest.begin();i!=p.manifest.end();++i)if(!known.contains(i->first))p.info.unsupportedFeatures.push_back(i->first);
    if(p.manifest.contains("dependencies")){
        require(p.manifest["dependencies"].is_array()&&p.manifest["dependencies"].array().size()<=64,"Plugin dependencies must be a bounded array");
        for(const auto& v:p.manifest["dependencies"].array()){require(v.is_text()&&!v.text().empty()&&v.text().size()<=256,"Invalid plugin dependency");p.info.dependencies.push_back(v.text());}
        agent_text::unique(p.info.dependencies);
    }
    return p;
}
std::string expand(const std::string& value,const PluginInfo& plugin){
    static const agent_text::Pattern vars(R"(\$\{CLAUDE_PLUGIN_(ROOT|DATA)\})");
    std::string result;std::ptrdiff_t offset=0;auto matches=vars.scan(value);
    while(matches.hasNext()){const auto m=matches.next();result+=value.substr(offset,m.start()-offset);
        result+=m.group(1)=="ROOT"?plugin.root:plugin.dataDirectory;offset=m.end();}
    return result+value.substr(offset);
}
ii::json::Item expandJson(const ii::json::Item& v,const PluginInfo& p,int depth=0){
    require(depth<=32,"Plugin configuration depth exceeds limit",ErrorCode::ResourceLimit);
    if(v.is_text())return expand(v.text(),p);
    if(v.is_array()){ii::json::Array a;for(const auto& item:v.array())a.push_back(expandJson(item,p,depth+1));return a;}
    if(v.is_object()){ii::json::Object o;const auto input=v.object();for(auto i=input.begin();i!=input.end();++i)o[i->first]=expandJson(i->second,p,depth+1);return o;}
    return v;
}
std::string localName(std::string path){agent_text::substitute(path,'/',':');for(const auto& part:ii::core::split_fields(path, ':'))identifier(part);return path;}
// Standard component directories are additive with explicit manifest entries.
void compile(Package& p,PluginSnapshot& snapshot,const CancellationToken& token){
    auto& info=p.info;const auto root=info.root;std::set<std::string> skills,agents,files;
    std::map<std::string,std::string> skillAliases,agentAliases;
    std::vector<SkillSource> skillSources;std::vector<AgentProfileSource> agentSources;
    int scanned=0;
    auto addDocument=[&](const std::string& path,const std::string& local,bool agent){
        token.throwIfCancelled();const auto key=(agent?"agent:":"skill:")+path;
        if(files.contains(key))return;files.insert(key);
        const auto bytes=detail::readContextFile(root,path,128*1024,token);
        auto component=local;
        if(agent){
            const auto fields=detail::readFrontmatter(bytes,token).fields;
            if(fields.contains("name")){
                require(fields["name"].is_text(),"Plugin agent name must be a string");
                if(!fields["name"].text().empty())component=local.substr(0,local.rfind('/')+1)+identifier(fields["name"].text());
            }
        }
        const auto localId=localName(component),full=info.name+':'+localId;require(full.size()<=128,"Plugin component name exceeds limit");
        auto& names=agent?agents:skills;require(!names.contains(full),"Duplicate plugin component name");names.insert(full);
        if(agent){AgentProfileSource s;s.name=full;s.root=root;s.path=path;s.sha256=digest(bytes);s.pluginRoot=root;s.pluginData=info.dataDirectory;
            agentSources.push_back(s);agentAliases[localId]=full;
        }else{SkillSource s;s.name=full;s.root=root;s.path=path;s.sha256=digest(bytes);s.pluginRoot=root;s.pluginData=info.dataDirectory;
            skillSources.push_back(s);skillAliases[localId]=full;}
    };
    auto documents=[&](const std::string& path,const std::string& kind,const std::string& explicitName=std::string()){
        const iiFileProvider::fsio::PathInfo file(path);
        if(file.regular()){require(path.ends_with(".md"),"Plugin document must be Markdown");
            addDocument(path,explicitName.empty()?file.stem():explicitName,kind=="agents");return;}
        require(file.directory(),"Plugin component must be a file or directory");
        if(iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(path).join("SKILL.md")).exists()&&kind!="agents"){
            addDocument(boundedPath(root,iiFileProvider::fsio::PathInfo(root).relative(iiFileProvider::fsio::PathInfo(path).join("SKILL.md"))),
                explicitName.empty()?file.name():explicitName,false);return;
        }
        agent_files::DirectoryWalk it(path,{.hidden=true},true);std::vector<std::string> candidates;
        while(it.hasNext()){token.throwIfCancelled();require(++scanned<=8192,"Plugin component scan exceeds limit",ErrorCode::ResourceLimit);
            const auto candidate=it.next();require(!iiFileProvider::fsio::PathInfo(candidate).linked(),"Plugin component contains a symlink");
            if(iiFileProvider::fsio::PathInfo(candidate).regular()&&candidate.ends_with(".md")&&(kind!="skills"||iiFileProvider::fsio::PathInfo(candidate).name()=="SKILL.md"))candidates.push_back(candidate);}
        std::ranges::sort(candidates);
        for(const auto& candidate:candidates){
            auto local=iiFileProvider::fsio::PathInfo(path).relative(candidate);
            if(local.ends_with("/SKILL.md"))local.erase(local.size()-(9));else local.erase(local.size()-(3));
            addDocument(candidate,local,kind=="agents");
        }
    };
    for(const std::string kind:{"skills","commands","agents"}){
        const auto standard=boundedPath(root,kind,false);if(!standard.empty())documents(standard,kind);
        std::function<void(const ii::json::Item&)> add=[&](const ii::json::Item& value){
            if(value.is_text()){documents(boundedPath(root,value.text()),kind);return;}
            if(value.is_array()){require(value.array().size()<=128,"Too many plugin component paths");for(const auto& v:value.array())add(v);return;}
            if(kind=="commands"&&value.is_object()){
                const auto commands=value.object();
                for(auto i=commands.begin();i!=commands.end();++i){
                    if(i->second.is_text())documents(boundedPath(root,i->second.text()),kind,identifier(i->first));
                    else if(i->second.is_object()&&i->second.object()["source"].is_text()){
                        const auto config=i->second.object();documents(boundedPath(root,config["source"].text()),kind,identifier(i->first));
                        for(auto c=config.begin();c!=config.end();++c)if(c->first!="source")info.unsupportedFeatures.push_back("commands."+i->first+'.'+c->first);
                    }else info.unsupportedFeatures.push_back("commands."+i->first);
                }
                return;
            }
            throw Error(ErrorCode::InvalidArgument,"Invalid plugin component paths");
        };
        if(p.manifest.contains(kind))add(p.manifest[kind]);
    }
    for(auto& s:skillSources){s.agentAliases=agentAliases;snapshot.skills.push_back(s);}
    for(auto& s:agentSources){s.skillAliases=skillAliases;snapshot.agents.push_back(s);}
    info.contributions={{"skills",skillSources.size()},{"agents",agentSources.size()},{"hooks",0},{"mcp",0},{"lsp",0}};
    std::set<std::string> hookFiles;
    std::function<void(const ii::json::Item&)> addHooks=[&](const ii::json::Item& value){
        if(value.is_array()){require(value.array().size()<=128,"Too many plugin hook files");for(const auto& v:value.array())addHooks(v);return;}
        ii::json::Object settings;
        if(value.is_text()){const auto path=boundedPath(root,value.text());if(hookFiles.contains(path))return;hookFiles.insert(path);settings=jsonFile(root,path,token);}
        else{require(value.is_object(),"Invalid plugin hooks");settings=value.object();}
        require(settings["hooks"].is_object(),"Plugin hook configuration requires hooks");
        snapshot.hooks.push_back({info.name,root,info.dataDirectory,settings});info.contributions["hooks"]=info.contributions["hooks"].int32()+1;
    };
    if(!boundedPath(root,"hooks/hooks.json",false).empty())addHooks("hooks/hooks.json");
    if(p.manifest.contains("hooks"))addHooks(p.manifest["hooks"]);
    for(const std::string kind:{"mcpServers","lspServers"}){
        ii::json::Object servers;std::set<std::string> sourceFiles;
        std::function<void(const ii::json::Item&)> add=[&](const ii::json::Item& value){
            if(value.is_array()){require(value.array().size()<=128,"Too many plugin server sources");for(const auto& v:value.array())add(v);return;}
            ii::json::Object input;
            if(value.is_text()){
                if(value.text().contains("://")||value.text().ends_with(".mcpb")){info.unsupportedFeatures.push_back(kind+":mcpb-or-url");return;}
                const auto path=boundedPath(root,value.text());if(sourceFiles.contains(path))return;sourceFiles.insert(path);input=jsonFile(root,path,token);
            }else{require(value.is_object(),"Invalid plugin server configuration");input=value.object();}
            if(input.contains(kind)){require(input[kind].is_object(),"Invalid plugin server map");input=input[kind].object();}
            for(auto i=input.begin();i!=input.end();++i){identifier(i->first);require(i->second.is_object(),"Invalid plugin server definition");servers[i->first]=i->second;}
            require(servers.size()<=64,"Too many plugin servers",ErrorCode::ResourceLimit);
        };
        const auto standard=kind=="mcpServers"?std::string(".mcp.json"):std::string(".lsp.json");
        if(!boundedPath(root,standard,false).empty())add(standard);
        if(p.manifest.contains(kind))add(p.manifest[kind]);
        for(auto i=servers.begin();i!=servers.end();++i){
            auto value=(kind=="mcpServers"?i->second:expandJson(i->second,info)).object();bool supported=true;
            const std::set<std::string> allowed=kind=="mcpServers"?std::set<std::string>{"command","args","env","cwd","type","url","headers","disabled","alwaysLoad","appId","initializeTimeoutMs","requestTimeoutMs"}
                :std::set<std::string>{"command","args","extensionToLanguage","env","initializationOptions","settings","transport"};
            for(auto f=value.begin();f!=value.end();++f)if(!allowed.contains(f->first)){info.unsupportedFeatures.push_back(kind+'.'+i->first+'.'+f->first);supported=false;}
            if(kind=="mcpServers"){
                const auto type=value.field("type").text("stdio");
                if(type!="stdio"&&type!="http"&&type!="streamable-http"){info.unsupportedFeatures.push_back(kind+'.'+i->first+":transport");supported=false;}
            }else{
                if(value.contains("transport")&&value["transport"]!="stdio"){info.unsupportedFeatures.push_back(kind+'.'+i->first+":transport");supported=false;}
                value.erase("transport");
            }
            if(!supported)continue;
            const auto name=std::string("plugin:")+info.name+':'+i->first;
            require(name.size()<=128,"Plugin server name exceeds the host limit");
            if(kind=="mcpServers"){
                // Resolve only plugin placeholders here. McpConnections still expands
                // host environment variables without reevaluating replacement values.
                if(!value.contains("type")||value["type"]=="stdio"){
                    require(!value.contains("env")||value["env"].is_object(),"Invalid plugin MCP environment");
                    auto env=value.field("env").object();env["CLAUDE_PLUGIN_ROOT"]="${CLAUDE_PLUGIN_ROOT}";env["CLAUDE_PLUGIN_DATA"]="${CLAUDE_PLUGIN_DATA}";value["env"]=env;
                }
                snapshot.mcpVariables[name]={{"CLAUDE_PLUGIN_ROOT",root},{"CLAUDE_PLUGIN_DATA",info.dataDirectory}};
                snapshot.mcpServers[name]=value;info.contributions["mcp"]=info.contributions["mcp"].int32()+1;
            }else{
                auto env=value.field("env").object();env["CLAUDE_PLUGIN_ROOT"]=root;env["CLAUDE_PLUGIN_DATA"]=info.dataDirectory;value["env"]=env;
                const auto lsp=lspOptionsFromJson({{"servers",ii::json::Object{{name,value}}}});
                snapshot.lsp.servers.append_range(lsp.servers);info.contributions["lsp"]=info.contributions["lsp"].int32()+1;
            }
        }
    }
    agent_text::unique(info.unsupportedFeatures);std::ranges::sort(info.unsupportedFeatures);info.status="configured";
}
}
ii::json::Object PluginInfo::toJson(bool paths) const {
    ii::json::Object result{{"name",name},{"version",version},{"description",description},{"sha256",sha256},{"enabled",enabled},{"status",status},
        {"dependencies",ii::json::string_array(dependencies)},{"blocked_by",ii::json::string_array(blockedBy)},
        {"unsupported_features",ii::json::string_array(unsupportedFeatures)},{"contributions",contributions}};
    if(paths){result["root"]=root;result["data_directory"]=dataDirectory;}return result;
}
ii::json::Object PluginSnapshot::toJson() const {
    ii::json::Array items;for(const auto& p:plugins)items.push_back(p.toJson());
    return {{"schema","iisacc.plugins/1"},{"revision",revision},{"lifecycle","startup_snapshot"},{"reload_requires_restart",true},{"plugins",items}};
}
PluginStore::PluginStore(PluginStoreOptions o):options(std::move(o)){
    require(!options.directory.empty()&&iiFileProvider::fsio::path(options.directory).is_absolute()&&!iiFileProvider::fsio::PathInfo(options.directory).root()
        &&options.maxPlugins>=1&&options.maxPlugins<=256&&options.maxEntries>=1&&options.maxEntries<=65536
        &&options.maxFileBytes>=1&&options.maxFileBytes<=64*1024*1024&&options.maxPackageBytes>=1&&options.maxPackageBytes<=1024LL*1024*1024,"Invalid plugin store options");
    privateDirectory(options.directory);options.directory=iiFileProvider::fsio::PathInfo(options.directory).canonical();
    privateDirectory(iiFileProvider::fsio::PathInfo(options.directory).join("cache"));privateDirectory(iiFileProvider::fsio::PathInfo(options.directory).join("data"));
}
std::string PluginStore::directory() const{return options.directory;}
PluginInfo PluginStore::install(const std::string& input,bool enabled,const CancellationToken& token){
    token.throwIfCancelled();const iiFileProvider::fsio::PathInfo source(input);const auto root=source.canonical();
    require(!root.empty()&&source.directory()&&!source.linked()&&!iiFileProvider::fsio::PathInfo(root).root()
        &&!inside(root,options.directory)&&!inside(options.directory,root),"Plugin source and store must be separate directories");
    StoreLock lock(options.directory);auto state=readState(options);
    const auto sourceName=metadata(root,{},token).info.name;
    const auto parent=iiFileProvider::fsio::PathInfo(cacheRoot(options,sourceName,"stage")).parent();
    privateDirectory(parent);
    iiFileProvider::native::TemporaryDirectory staging(iiFileProvider::fsio::path(parent));
    require(staging.isValid(),"Cannot stage plugin package",ErrorCode::StorageFailure);
    const auto stagedPath=iiFileProvider::fsio::text(staging.path());
    const auto hash=packageTree(root,options,stagedPath,token);
    auto package=metadata(stagedPath,{},token);PluginSnapshot validate;compile(package,validate,token);
    SkillOptions skills;skills.includeProject=false;skills.sources=validate.skills;
    (void)discoverSkills(stagedPath,skills,token);
    AgentProfileOptions agents;agents.includeProject=false;agents.includeBuiltins=false;agents.pluginSources=validate.agents;
    require(discoverAgentProfiles(stagedPath,agents,{},token).failedFiles.empty(),"Invalid plugin agent profile");
    require(state.contains(package.info.name)||state.size()<options.maxPlugins,"Installed plugin count exceeded",ErrorCode::ResourceLimit);
    require(package.info.name==sourceName,"Plugin identity changed while staging",ErrorCode::StorageFailure);
    const auto target=cacheRoot(options,package.info.name,hash);
    if(iiFileProvider::fsio::PathInfo(target).exists()){
        require(!iiFileProvider::fsio::PathInfo(target).linked()&&packageTree(target,options,{},token)==hash,"Existing plugin cache was modified",ErrorCode::StorageFailure);
    }else{
        require(iiFileProvider::native::publishDirectoryExclusive(staging.path(),iiFileProvider::fsio::path(target)).succeeded,
            "Cannot publish plugin cache",ErrorCode::StorageFailure);staging.release();
    }
    const auto data=iiFileProvider::fsio::PathInfo(options.directory).join("data/"+package.info.name);privateDirectory(data);
    state[package.info.name]=ii::json::Object{{"version",package.info.version},{"sha256",hash},{"enabled",enabled}};
    token.throwIfCancelled();writeState(options,state);
    package.info.sha256=hash;package.info.root=target;package.info.dataDirectory=data;package.info.enabled=enabled;package.info.status=enabled?"selected":"disabled";return package.info;
}
void PluginStore::setEnabled(const std::string& input,bool enabled){
    const auto name=identifier(input);StoreLock lock(options.directory);auto state=readState(options);
    require(state.contains(name),"Plugin is not installed",ErrorCode::NotFound);auto record=state[name].object();record["enabled"]=enabled;state[name]=record;writeState(options,state);
}
void PluginStore::uninstall(const std::string& input){
    const auto name=identifier(input);StoreLock lock(options.directory);auto state=readState(options);
    require(state.contains(name),"Plugin is not installed",ErrorCode::NotFound);state.erase(name);writeState(options,state);
}
ii::json::Array PluginStore::list() const {
    StoreLock lock(options.directory);const auto state=readState(options);ii::json::Array result;
    for(auto i=state.begin();i!=state.end();++i){auto item=i->second.object();item["name"]=i->first;result.push_back(item);}return result;
}
PluginSnapshot PluginStore::snapshot(const CancellationToken& token) const {
    StoreLock lock(options.directory);const auto state=readState(options);PluginSnapshot result;result.storeDirectory=options.directory;
    result.revision=digest(ii::json::serialize(state));std::map<std::string,Package> packages;
    for(auto it=state.begin();it!=state.end();++it){
        token.throwIfCancelled();const auto record=it->second.object();const auto hash=record["sha256"].text();const auto root=cacheRoot(options,it->first,hash);
        Package p;
        if(record["enabled"].flag()){
            require(!iiFileProvider::fsio::PathInfo(root).linked()&&iiFileProvider::fsio::PathInfo(root).directory()&&packageTree(root,options,{},token)==hash,"Plugin cache integrity check failed",ErrorCode::StorageFailure);
            p=metadata(root,iiFileProvider::fsio::PathInfo(options.directory).join("data/"+it->first),token);
            require(iiFileProvider::fsio::PathInfo(p.info.dataDirectory).directory()&&!iiFileProvider::fsio::PathInfo(p.info.dataDirectory).linked()
                &&iiFileProvider::fsio::PathInfo(p.info.dataDirectory).canonical()==p.info.dataDirectory,"Plugin data directory was replaced",ErrorCode::StorageFailure);
            require(p.info.name==it->first&&p.info.version==record["version"].text(),"Plugin identity does not match installed state",ErrorCode::StorageFailure);
        }else{p.info.name=it->first;p.info.version=record["version"].text();p.info.status="disabled";}
        p.info.enabled=record["enabled"].flag();p.info.sha256=hash;packages[it->first]=p;
    }
    std::set<std::string> visiting,finished;
    std::function<bool(const std::string&)> load=[&](const std::string& name){
        if(!packages.contains(name)||!packages[name].info.enabled)return false;
        auto& p=packages[name];
        if(finished.contains(name))return p.info.status=="configured";
        if(visiting.contains(name))return false;
        visiting.insert(name);
        for(const auto& dependency:p.info.dependencies)if(!load(dependency))p.info.blockedBy.push_back(dependency);
        visiting.erase(name);finished.insert(name);
        if(!p.info.blockedBy.empty()){p.info.status="blocked";return false;}
        compile(p,result,token);return true;
    };
    for(auto i=packages.begin();i!=packages.end();++i)load(i->first);
    for(auto i=packages.begin();i!=packages.end();++i)result.plugins.push_back(i->second.info);
    return result;
}
}
