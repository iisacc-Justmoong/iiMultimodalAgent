#include <AgentFiles.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <cstdint>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/AgentProfiles.h>
#include <iiMultimodalAgent/agent/Frontmatter.h>
#include <iiMultimodalAgent/agent/ContextFile.h>
#include <cmath>
#include <algorithm>
namespace iiMultimodalAgent::agent {
namespace {
void require(bool ok,const std::string& message,ErrorCode code=ErrorCode::InvalidArgument){if(!ok)throw Error(code,message);}
bool inside(const std::string& path,const std::string& root){return path==root||path.starts_with(root+'/');}
std::string name(const ii::json::Item& value){
    const auto s=value.text();static const agent_text::Pattern valid("\\A[A-Za-z0-9][A-Za-z0-9_.:-]{0,127}\\z");
    require(value.is_text()&&valid.search(s).matched(),"Invalid agent profile name");return s;
}
std::string text(const ii::json::Object& object,const std::string& key,int limit,bool required=false){
    if(!object.contains(key)){require(!required,"Missing agent profile field: "+key);return {};}
    const auto value=object[key];require(value.is_text()&&value.text().size()<=limit&&!value.text().contains('\0')
        &&(!required||!ii::core::trim_ascii(value.text()).empty()),"Invalid agent profile field: "+key);return value.text();
}
bool flag(const ii::json::Object& o,const std::string& key){
    if(!o.contains(key))return false;const auto v=o[key];if(v.is_boolean())return v.flag();
    require(v=="true"||v=="false","Agent profile flag must be boolean: "+key);return v=="true";
}
std::vector<std::string> list(const ii::json::Item& value,bool tools){
    std::vector<std::string> result;
    if(value.missing())return tools?std::vector<std::string>{"*"}:std::vector<std::string>{};
    if(value.null())return {};
    if(value.is_text())result=agent_text::Pattern("[,\\s]+").tokens(value.text());
    else {require(value.is_array(),"Agent profile list must be a string or array");for(const auto& item:value.array()){
        require(item.is_text(),"Agent profile list must contain strings");const auto s=ii::core::trim_ascii(item.text());if(!s.empty())result.push_back(s);
    }}
    require(result.size()<=256,"Agent profile list exceeds limit",ErrorCode::ResourceLimit);
    for(const auto& item:result)require(item.size()<=256&&!item.contains('\0'),"Invalid agent profile list item");
    if(tools&&std::ranges::contains(result, "*"))return {"*"};agent_text::unique(result);return result;
}
SubagentDefinition parse(std::string agentName,const ii::json::Object& fields,const std::string& body,bool json){
    SubagentDefinition p;p.name=name(agentName);p.description=text(fields,"description",4096,true);
    p.systemPrompt=json?text(fields,"prompt",1024*1024,true):ii::core::trim_ascii(body);require(!p.systemPrompt.empty(),"Agent profile prompt is empty");
    p.model=ii::core::trim_ascii(text(fields,"model",256));if(ii::core::ascii_lower(p.model).compare(ii::core::ascii_lower("inherit"))==0)p.model.clear();
    p.tools=list(fields.field("tools"),true);p.disallowedTools=fields.contains("disallowedTools")?list(fields["disallowedTools"],true):std::vector<std::string>{};
    p.skills=list(fields.field("skills"),false);p.initialPrompt=text(fields,"initialPrompt",65536);p.background=flag(fields,"background");
    p.readOnly=flag(fields,"readOnly");p.permissionMode=text(fields,"permissionMode",64);
    require(p.permissionMode.empty()||std::set<std::string>{"default","inherit","acceptEdits","dontAsk","bypassPermissions","plan","auto"}.contains(p.permissionMode),"Unknown agent permission mode");
    if(p.permissionMode=="auto")p.unsupportedFeatures.push_back("permissionMode:auto");
    if(fields.contains("maxTurns")){
        const auto v=fields["maxTurns"];bool ok=false;double n=v.is_text()?agent_text::decimal<int>(v.text(),&ok):v.number(-1);ok|=v.is_number();
        require(ok&&std::isfinite(n)&&std::floor(n)==n&&n>=1&&n<=10000,"Invalid agent maxTurns");p.maxTurns=int(n);
    }
    const std::set<std::string> supported{"name","description","prompt","tools","disallowedTools","model","skills","initialPrompt","background","maxTurns","permissionMode","readOnly","color"};
    for(auto i=fields.begin();i!=fields.end();++i)if(!supported.contains(i->first)){p.metadata[i->first]=i->second;p.unsupportedFeatures.push_back(i->first);}
    if(fields.contains("color"))p.metadata["color"]=text(fields,"color",64);
    for(const auto* patterns:{&p.tools,&p.disallowedTools})for(const auto& pattern:*patterns)if(pattern.contains('(')||pattern.contains(')'))p.unsupportedFeatures.push_back("tool-argument-rules");
    agent_text::unique(p.unsupportedFeatures);return p;
}
std::vector<SubagentDefinition> builtins(){
    SubagentDefinition general;general.source="built-in";
    general.systemPrompt="Carry out the delegated task with the available tools. Report observed results and unresolved limitations.";
    auto explore=general;explore.name="Explore";explore.description="Find and inspect files, symbols and available application data without modifying them.";
    explore.systemPrompt="Investigate the requested workspace or application information using read-only tools. Ground findings in observed paths and results.";explore.readOnly=true;
    auto plan=explore;plan.name="Plan";plan.description="Inspect the current implementation and propose an actionable implementation plan.";
    plan.systemPrompt="Read relevant source and constraints, then propose concrete changes and validation steps. Do not modify files or application state.";plan.permissionMode="plan";
    return {general,explore,plan};
}
std::string fileIdentity(const std::string& path){
#if defined(__unix__) || defined(__APPLE__)
    struct stat info{};if(::stat(std::string(path).data(),&info)==0)return std::to_string(std::uint64_t(info.st_dev))+':'+std::to_string(std::uint64_t(info.st_ino));
#endif
    return path;
}
}
ii::json::Object SubagentDefinition::toJson(bool includePrompt) const {
    ii::json::Object result{{"name",name},{"description",description},{"model",model},{"tools",ii::json::string_array(tools)},
        {"disallowed_tools",ii::json::string_array(disallowedTools)},{"read_only",readOnly},{"max_turns",maxTurns},
        {"skills",ii::json::string_array(skills)},{"background",background},{"permission_mode",permissionMode},
        {"source",source},{"path",path},{"directory",directory},{"sha256",sha256},{"unsupported_features",ii::json::string_array(unsupportedFeatures)}};
    if(metadata.contains("color"))result["color"]=metadata["color"];
    // Unimplemented hooks/MCP fields may contain private host values. Only the
    // private persisted execution record includes them, never the model catalog.
    if(includePrompt){result["system_prompt"]=systemPrompt;result["initial_prompt"]=initialPrompt;result["metadata"]=metadata;}
    return result;
}
const SubagentDefinition& AgentProfileCatalog::find(const std::string& name) const {
    for(const auto& profile:profiles)if(profile.name==name)return profile;
    throw Error(ErrorCode::NotFound,"Unknown or invalid agent profile: "+name);
}
ii::json::Object AgentProfileCatalog::toJson() const {
    ii::json::Array entries;for(const auto& p:profiles)entries.push_back(p.toJson());return {{"profiles",entries},{"shadowed",shadowed},{"failed_files",failedFiles}};
}
AgentProfileCatalog discoverAgentProfiles(const std::string& workspace,const AgentProfileOptions& options,const std::vector<SubagentDefinition>& host,const CancellationToken& token){
    token.throwIfCancelled();AgentProfileCatalog catalog;
    if(!options.enabled){catalog.profiles=host;if(catalog.profiles.empty())catalog.profiles.push_back(SubagentDefinition{});return catalog;}
    require(options.maxFileBytes>0&&options.maxFileBytes<=1024*1024&&options.maxTotalBytes>0&&options.maxTotalBytes<=16*1024*1024
        &&options.maxProfiles>=1&&options.maxProfiles<=1024&&options.maxScannedEntries>=1&&options.maxScannedEntries<=65536
        &&options.directories.size()+options.pluginDirectories.size()<=64&&options.pluginSources.size()<=options.maxProfiles&&host.size()<=128&&options.overrides.size()<=128,"Invalid agent profile discovery limits");
    const auto cwd=iiFileProvider::fsio::PathInfo(workspace).canonical();require(!cwd.empty()&&iiFileProvider::fsio::PathInfo(cwd).directory()&&!iiFileProvider::fsio::PathInfo(cwd).root(),"Invalid agent profile workspace");
    std::set<std::string> names,roots,files;int scanned=0; std::int64_t total=0;
    auto add=[&](SubagentDefinition profile){
        name(profile.name);
        if(names.contains(profile.name)){catalog.shadowed.push_back(ii::json::Object{{"name",profile.name},{"source",profile.source},{"path",profile.path}});return;}
        require(catalog.profiles.size()<options.maxProfiles,"Agent profile count exceeds limit",ErrorCode::ResourceLimit);
        names.insert(profile.name);catalog.profiles.push_back(std::move(profile));
    };
    auto scan=[&](const std::string& input,const std::string& source,const std::string& confinement=std::string()){
        if(input.empty())return;
        require(input.size()<=4096&&!input.contains('\0')&&!input.starts_with('~')&&!input.contains("://"),"Invalid agent profile directory");
        iiFileProvider::fsio::PathInfo info(iiFileProvider::fsio::path(input).is_absolute()?input:iiFileProvider::fsio::PathInfo(cwd).join(input));if(!info.exists()&&!info.linked())return;
        const auto root=info.canonical();require(!root.empty()&&info.directory()&&!iiFileProvider::fsio::PathInfo(root).root(),"Agent profiles path must be a directory");
        require(confinement.empty()||inside(root,confinement),"Project agent directory escapes its scope");if(roots.contains(root))return;roots.insert(root);
        agent_files::DirectoryWalk it(root,{.hidden=true},true);std::vector<std::string> candidates;
        while(it.hasNext()){token.throwIfCancelled();require(++scanned<=options.maxScannedEntries,"Agent scan exceeds entry limit",ErrorCode::ResourceLimit);const auto path=it.next();if(path.ends_with(".md")&&!iiFileProvider::fsio::PathInfo(path).directory())candidates.push_back(path);}
        std::ranges::sort(candidates);
        for(const auto& candidate:candidates){
            token.throwIfCancelled();const auto path=iiFileProvider::fsio::PathInfo(candidate).canonical();std::string bytes;
            try {
                require(!path.empty()&&inside(path,root),"Agent profile symlink escapes its directory");
                const auto identity=fileIdentity(path);if(files.contains(identity)){catalog.shadowed.push_back(ii::json::Object{{"path",path},{"source",source},{"reason","duplicate_file"}});continue;}
                bytes=detail::readContextFile(root,path,options.maxFileBytes,token);files.insert(identity);
            }catch(const Error& e){if(e.code()==ErrorCode::Cancelled)throw;catalog.failedFiles.push_back(ii::json::Object{{"path",candidate},{"source",source},{"error",std::string(e.what())}});continue;}
            total+=bytes.size();require(total<=options.maxTotalBytes,"Agent profiles exceed total byte limit",ErrorCode::ResourceLimit);std::string claimed;
            try {
                const auto document=detail::readFrontmatter(bytes,token);if(!document.fields.contains("name"))continue;
                claimed=name(document.fields["name"]);
                if(names.contains(claimed)){catalog.shadowed.push_back(ii::json::Object{{"name",claimed},{"path",path},{"source",source}});continue;}
                auto profile=parse(claimed,document.fields,document.body,false);profile.path=path;profile.directory=iiFileProvider::fsio::PathInfo(path).parent();profile.source=source;
                profile.sha256=std::string(iiFileProvider::native::sha256(bytes));add(std::move(profile));
            }catch(const Error& e){
                if(e.code()==ErrorCode::Cancelled||e.code()==ErrorCode::ResourceLimit)throw;
                if(!claimed.empty())names.insert(claimed); // A broken winning definition must not reveal a weaker fallback.
                catalog.failedFiles.push_back(ii::json::Object{{"name",claimed},{"path",path},{"source",source},{"error",std::string(e.what())}});
            }
        }
    };
    scan(options.managedDirectory,"managed");
    const auto overrideBytes=ii::json::serialize(options.overrides).size();
    total+=options.overrides.empty()?0:overrideBytes;require(total<=options.maxTotalBytes,"Agent JSON overrides exceed total byte limit",ErrorCode::ResourceLimit);
    for(auto it=options.overrides.begin();it!=options.overrides.end();++it){
        token.throwIfCancelled();name(it->first);
        if(names.contains(it->first)){catalog.shadowed.push_back(ii::json::Object{{"name",it->first},{"source","flag"}});continue;}
        require(it->second.is_object(),"JSON agent definition must be an object");auto p=parse(it->first,it->second.object(),{},true);p.source="flag";
        p.sha256=std::string(iiFileProvider::native::sha256(ii::json::serialize(it->second.object())));add(std::move(p));
    }
    for(auto p:host){p.source="host";add(std::move(p));}
    for(const auto& dir:options.directories)scan(dir,"flag");
    if(options.includeProject){
        std::string boundary;if(!options.projectBoundary.empty()){boundary=iiFileProvider::fsio::PathInfo(options.projectBoundary).canonical();require(!boundary.empty()&&inside(cwd,boundary),"Agent project boundary must contain the workspace");}
        std::string current=cwd;int depth=0;
        for(;;){
            require(++depth<=128,"Agent project hierarchy exceeds limit",ErrorCode::ResourceLimit);scan(iiFileProvider::fsio::PathInfo(current).join(".claude/agents"),"project",current);
            if((!boundary.empty()&&current==boundary)||(boundary.empty()&&(iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(current).join(".git")).exists()||(!options.homeBoundary.empty() && current==iiFileProvider::fsio::PathInfo(options.homeBoundary).canonical())))||iiFileProvider::fsio::PathInfo(current).root())break;
            current=iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(current).join("..")).canonical();require(!current.empty(),"Cannot resolve agent project ancestor");
        }
    }
    scan(options.userDirectory,"user");for(const auto& dir:options.pluginDirectories)scan(dir,"plugin");
    for (const auto& source : options.pluginSources) {
        token.throwIfCancelled(); const auto claimed = name(source.name);
        if (names.contains(claimed)) { catalog.shadowed.push_back(ii::json::Object{{"name",claimed},{"source","plugin"},{"path",source.path}}); continue; }
        try {
            require(iiFileProvider::fsio::path(source.root).is_absolute() && iiFileProvider::fsio::path(source.path).is_absolute(), "Plugin agent paths must be absolute");
            const auto root = iiFileProvider::fsio::PathInfo(source.root).canonical(), path = iiFileProvider::fsio::PathInfo(source.path).canonical();
            require(!root.empty() && !iiFileProvider::fsio::PathInfo(root).root() && !path.empty() && inside(path,root), "Plugin agent escapes its root");
            const auto bytes = detail::readContextFile(root,path,options.maxFileBytes,token);
            total += bytes.size(); require(total <= options.maxTotalBytes,"Agent profiles exceed total byte limit",ErrorCode::ResourceLimit);
            const auto digest = std::string(iiFileProvider::native::sha256(bytes));
            require(!source.sha256.empty() && digest == source.sha256,"Plugin agent changed after activation",ErrorCode::StorageFailure);
            const auto document = detail::readFrontmatter(bytes,token);
            auto fields=document.fields;
            if(!fields.contains("description"))fields["description"]="Agent from "+source.name+" plugin";
            auto profile = parse(claimed,fields,document.body,false);
            // Single pass: replacement paths cannot introduce another variable.
            auto expand = [&](const std::string& input) {
                std::string out; std::ptrdiff_t offset = 0;
                static const agent_text::Pattern variables(R"(\$\{CLAUDE_PLUGIN_(ROOT|DATA)\})");
                auto matches = variables.scan(input);
                while (matches.hasNext()) { const auto match = matches.next(); out += input.substr(offset,match.start()-offset);
                    out += match.group(1)=="ROOT" ? source.pluginRoot : source.pluginData; offset=match.end(); }
                return out+input.substr(offset);
            };
            profile.systemPrompt=expand(profile.systemPrompt); profile.initialPrompt=expand(profile.initialPrompt);
            for(auto& skill:profile.skills) if(source.skillAliases.contains(skill)) skill=agent_text::lookup(source.skillAliases,skill);
            profile.source="plugin"; profile.path=path; profile.directory=iiFileProvider::fsio::PathInfo(path).parent(); profile.sha256=digest; add(std::move(profile));
        } catch(const Error& e) {
            if(e.code()==ErrorCode::Cancelled||e.code()==ErrorCode::ResourceLimit)throw;
            names.insert(claimed);catalog.failedFiles.push_back(ii::json::Object{{"name",claimed},{"path",source.path},{"source","plugin"},{"error",std::string(e.what())}});
        }
    }
    if(options.includeBuiltins)for(auto p:builtins())add(std::move(p));
    return catalog;
}
}
