#include <iiFileProviderNativeDevice.h>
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
#include <iiMultimodalAgent/agent/PermissionSettings.h>
#include <iiMultimodalAgent/agent/PermissionRules.h>
#include <iiMultimodalAgent/agent/ContextFile.h>
#include <iiMultimodalAgent/agent/PermissionResponses.h>
#include <iiMultimodalAgent/agent/PermissionSettingsFile.h>
#include <algorithm>
#include <mutex>
#include <map>
#if defined(__unix__) || defined(__APPLE__)
#include <dirent.h>
#include <cerrno>
#endif

namespace iiMultimodalAgent::agent {
namespace {
void require(bool condition, const std::string& text, ErrorCode code = ErrorCode::InvalidArgument) {
    if (!condition) throw Error(code, text);
}
std::string modeName(PermissionMode mode) {
    switch (mode) {
    case PermissionMode::AcceptEdits: return "acceptEdits";
    case PermissionMode::DontAsk: return "dontAsk";
    case PermissionMode::Bypass: return "bypassPermissions";
    case PermissionMode::Plan: return "plan";
    default: return "default";
    }
}
PermissionMode parseMode(const std::string& value) {
    for (auto mode : {PermissionMode::Default, PermissionMode::AcceptEdits, PermissionMode::DontAsk, PermissionMode::Bypass, PermissionMode::Plan})
        if (modeName(mode) == value) return mode;
    throw Error(ErrorCode::RuntimeUnavailable, "Unsupported permission mode: " + value);
}
std::string behaviorName(PermissionBehavior behavior) {
    return behavior == PermissionBehavior::Allow ? "allow" : behavior == PermissionBehavior::Deny ? "deny" : "ask";
}
struct Layer { std::string source, path, root, sha; ii::json::Object data; };
std::optional<std::string> settingsBytes(const std::string& root, const std::string& path, int maximum, const CancellationToken& token) {
    token.throwIfCancelled();
#if defined(__unix__) || defined(__APPLE__)
    // The host chooses root. Every component below it is opened without
    // following links. Only ENOENT means an optional source is absent.
    struct stat status{};
    if (::stat(std::string(root).data(),&status)) {
        if(errno==ENOENT)return std::nullopt;
        throw Error(ErrorCode::StorageFailure,"Cannot inspect settings root");
    }
    require(S_ISDIR(status.st_mode),"Settings root is not a directory",ErrorCode::StorageFailure);
    const auto relative=iiFileProvider::fsio::PathInfo(root).relative(path);
    require(relative!=".."&&!relative.starts_with("../")&&!iiFileProvider::fsio::path(relative).is_absolute(),"Settings path escapes its root");
    const auto canonical=iiFileProvider::fsio::PathInfo(root).canonical();
    int fd=::open(std::string(canonical).data(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    require(fd>=0,"Cannot open settings root",ErrorCode::StorageFailure);
    const auto parts=ii::core::split_fields(relative, '/');
    for(std::ptrdiff_t i=0;i<parts.size();++i) {
        const int next=::openat(fd,std::string(parts[i]).data(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|(i+1<parts.size()?O_DIRECTORY:O_NONBLOCK));
        const int error=errno;::close(fd);fd=next;
        if(fd<0) { if(error==ENOENT)return std::nullopt; throw Error(ErrorCode::StorageFailure,"Cannot safely open settings file"); }
    }
    if(::fstat(fd,&status)||!S_ISREG(status.st_mode)) { ::close(fd);throw Error(ErrorCode::StorageFailure,"Settings must be a regular file"); }
    iiFileProvider::native::Device file(false);
    file.attach(fd,true,{.read=true});
    auto bytes=agent_files::read(file,std::int64_t(maximum)+1);token.throwIfCancelled();
    require(!file.failed(),"Cannot read settings file",ErrorCode::StorageFailure);
    require(bytes.size()<=maximum&&(file.pos()==file.size()),"Settings file exceeds byte limit",ErrorCode::ResourceLimit);
    return bytes;
#else
    const iiFileProvider::fsio::PathInfo info(path);
    if(!info.exists()&&!info.linked())return std::nullopt;
    require(!info.linked(),"Settings links are unsupported");
    return detail::readContextFile(iiFileProvider::fsio::PathInfo(root).canonical(),path,maximum,token);
#endif
}
std::vector<std::string> fragments(const std::string& root,int maximum,const CancellationToken& token) {
    std::vector<std::string> paths; const auto path=root+"/managed-settings.d";
#if defined(__unix__) || defined(__APPLE__)
    const int fd=::open(std::string(path).data(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0) { if(errno==ENOENT)return {};throw Error(ErrorCode::StorageFailure,"Cannot open managed settings fragments"); }
    DIR* directory=::fdopendir(fd);
    if(!directory) { ::close(fd);throw Error(ErrorCode::StorageFailure,"Cannot enumerate managed settings fragments"); }
    try {
        for(;;) {
            token.throwIfCancelled();errno=0;const auto* entry=::readdir(directory);
            if(!entry) { require(errno==0,"Cannot enumerate managed settings fragments",ErrorCode::StorageFailure);break; }
            const auto name=std::string(entry->d_name);
            if(name.starts_with('.')||!name.ends_with(".json"))continue;
            require(paths.size()<maximum,"Too many managed settings fragments",ErrorCode::ResourceLimit);
            paths.push_back(path+'/'+name);
        }
    } catch(...) { ::closedir(directory);throw; }
    ::closedir(directory);
#else
    const iiFileProvider::fsio::PathInfo directory(path);
    require(!directory.exists()||directory.isReadable(),"Cannot enumerate managed settings fragments",ErrorCode::StorageFailure);
    for(const auto& name:directory.names({.suffix=".json"})) {
        if (name.starts_with('.')) continue;
        require(paths.size()<maximum,"Too many managed settings fragments",ErrorCode::ResourceLimit);paths.push_back(directory.join(name));
    }
#endif
    std::sort(paths.begin(),paths.end());return paths;
}
ii::json::Object merge(ii::json::Object base, const ii::json::Object& next) {
    for (auto i = next.begin(); i != next.end(); ++i) {
        if (i->second.is_object() && base.field(i->first).is_object()) base[i->first] = merge(base.field(i->first).object(), i->second.object());
        else if (i->second.is_array() && base.field(i->first).is_array()) {
            auto values = base.field(i->first).array();
            for (const auto& value : i->second.array()) if (!std::ranges::contains(values, value)) values.push_back(value);
            base[i->first] = values;
        } else base[i->first] = i->second;
    }
    return base;
}
void validate(const ii::json::Object& data) {
    const auto managed = data.field("allowManagedPermissionRulesOnly");
    require(managed.missing() || managed.is_boolean(), "allowManagedPermissionRulesOnly must be boolean");
    const auto value = data.field("permissions");
    require(value.missing() || value.is_object(), "permissions must be an object");
    const auto p = value.object();
    for (const auto& key : {"allow", "deny", "ask", "additionalDirectories"}) {
        const auto list = p.field(key); require(list.missing() || list.is_array(), std::string("permissions.") + key + " must be an array");
        std::vector<std::string> strings;
        for (const auto& item : list.array()) {
            require(item.is_text() && !item.text().contains('\0'), "Permission list entries must be strings");
            strings.push_back(item.text());
        }
        if (std::string(key) != "additionalDirectories") parsePermissionRules(strings);
    }
    const auto mode = p.field("defaultMode");
    require(mode.missing() || mode.is_text(), "permissions.defaultMode must be a string");
    if (mode.is_text()) parseMode(mode.text());
    for (const auto& key : {"disableBypassPermissionsMode", "disableAutoMode"}) {
        const auto flag = p.field(key); require(flag.missing() || flag == "disable", std::string("Invalid permissions.") + key);
    }
}
}
struct SettingsPermissionPolicy::Runtime {
    ii::json::Object permissions;
    std::optional<std::vector<PermissionRule>> cliRules;
    std::optional<std::vector<std::string>> cliDirectories;
    std::optional<PermissionMode> mode;
    std::set<std::string> removedDirectories;
    std::map<std::string,std::string> targets;
};
struct SettingsPermissionPolicy::State {
    std::mutex mutex;
    std::map<std::string,std::string> targets;
    std::map<std::string,Runtime> sessions;
};
SettingsPermissionPolicy::SettingsPermissionPolicy(PermissionSettingsOptions options, std::vector<PermissionRule> cli, std::vector<PermissionRule> host)
    : options_(std::move(options)), cliRules_(std::move(cli)), hostRules_(std::move(host)),state_(std::make_shared<State>()) {
    require(options_.maxFileBytes > 0 && options_.maxFileBytes <= 1024 * 1024 && options_.maxTotalBytes >= options_.maxFileBytes
        && options_.maxTotalBytes <= 16 * 1024 * 1024 && options_.maxFiles > 0 && options_.maxFiles <= 1024
        && options_.maxDirectories > 0 && options_.maxDirectories <= 1024
        && options_.additionalDirectories.size() <= options_.maxDirectories
        && options_.maxRuntimeSessions>0&&options_.maxRuntimeSessions<=65536
        && options_.updateLockTimeoutMs>0&&options_.updateLockTimeoutMs<=60000, "Invalid permission settings limits");
    options_.workingDirectory = iiFileProvider::fsio::PathInfo(options_.workingDirectory).canonical();
    require(!options_.workingDirectory.empty() && iiFileProvider::fsio::PathInfo(options_.workingDirectory).directory(), "Permission settings workspace must exist");
    for (const auto& source : options_.enabledSources) require(std::set<std::string>{"user", "project", "local"}.contains(source), "Unknown permission setting source: " + source);
    agent_text::unique(options_.enabledSources);
    for (auto* path : {&options_.userDirectory, &options_.managedDirectory, &options_.homeDirectory})
        if (!path->empty()) *path = iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(*path).absolute()).lexically_normal());
    for (auto& path : options_.flagFiles) { require(!ii::core::trim_ascii(path).empty(), "Empty settings file path"); path = iiFileProvider::fsio::PathInfo(path).absolute(); }
    auto merged=cliRules_;merged.append_range(hostRules_);RulePolicy(PermissionMode::Default,merged);
}
std::unique_ptr<SettingsPermissionPolicy> SettingsPermissionPolicy::workspacePolicy(const ToolContext& context) const {
    const auto root=iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical();
    if(root==options_.workingDirectory)return {};
    require(!root.empty()&&iiFileProvider::fsio::PathInfo(context.originalWorkingDirectory).canonical()==options_.workingDirectory,"Permission settings workspace mismatch");
    auto result=std::make_unique<SettingsPermissionPolicy>(*this);
    // CLI directory grants retain their original absolute authority. Project and
    // local settings are loaded afresh from the active execution workspace.
    for(auto& path:result->options_.additionalDirectories)if(iiFileProvider::fsio::path(path).is_relative()&&!path.starts_with('~'))path=iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(options_.workingDirectory).join(path)).absolute();
    result->options_.workingDirectory=root;return result;
}
PermissionSettingsSnapshot SettingsPermissionPolicy::snapshot(const CancellationToken& token) const {
    std::lock_guard guard(state_->mutex);Runtime runtime;return snapshotLocked({{}, {},options_.workingDirectory,{},token},runtime,{});
}
PermissionSettingsSnapshot SettingsPermissionPolicy::sessionSnapshot(const ToolContext& context) const {
    std::lock_guard guard(state_->mutex);auto runtime=agent_text::lookup(state_->sessions,context.sessionId);
    auto result=snapshotLocked(context,runtime,{});
    if(state_->sessions.contains(context.sessionId))state_->sessions[context.sessionId].targets=std::move(runtime.targets);
    return result;
}
PermissionSettingsSnapshot SettingsPermissionPolicy::snapshotLocked(const ToolContext& context,Runtime& runtime,const std::map<std::string,ii::json::Object>& replacements) const {
    const auto& token=context.cancellation;token.throwIfCancelled();
    auto directoryTargets=state_->targets, runtimeTargets=runtime.targets;
    std::vector<Layer> layers; std::int64_t total = 0;
    auto add = [&](std::string source, std::string path, std::string root, ii::json::Object data, std::string sha = {}) {
        token.throwIfCancelled(); require(layers.size() < options_.maxFiles, "Too many permission settings files", ErrorCode::ResourceLimit);
        validate(data); layers.push_back({std::move(source), std::move(path), std::move(root), std::move(sha), std::move(data)});
    };
    auto file = [&](const std::string& source, const std::string& path, const std::string& root, bool required = false) {
        token.throwIfCancelled(); const iiFileProvider::fsio::PathInfo info(path);
        const auto loaded=replacements.contains(path)?std::optional<std::string>(ii::json::serialize(replacements.at(path))):settingsBytes(root,path,options_.maxFileBytes,token);
        if(!loaded) { require(!required,"Settings file does not exist: "+path);return; }
        const auto& bytes=*loaded;
        total += bytes.size(); require(total <= options_.maxTotalBytes, "Permission settings exceed byte limit", ErrorCode::ResourceLimit);
        ii::json::Object data;
        if (!ii::core::trim_ascii(bytes).empty()) {
            const auto document = ii::json::read_document(bytes).value_or(ii::json::Item{});
            require(document.is_object(), "Settings file must contain a JSON object: " + path);
            data = document.object();
        }
        add(source, path, source == "userSettings" ? options_.userDirectory : source == "flagSettings" ? info.parent() : options_.workingDirectory,
            data, std::string(iiFileProvider::native::sha256(bytes)));
    };
    if (std::ranges::contains(options_.enabledSources, "user") && !options_.userDirectory.empty()) file("userSettings", options_.userDirectory + "/settings.json", options_.userDirectory);
    if (std::ranges::contains(options_.enabledSources, "project")) file("projectSettings", options_.workingDirectory + "/.claude/settings.json", options_.workingDirectory);
    if (std::ranges::contains(options_.enabledSources, "local")) file("localSettings", options_.workingDirectory + "/.claude/settings.local.json", options_.workingDirectory);
    for (const auto& path : options_.flagFiles) file("flagSettings", path, iiFileProvider::fsio::PathInfo(path).parent(), true);
    if (!options_.inlineSettings.empty()) {
        const auto bytes = ii::json::serialize(options_.inlineSettings); total += bytes.size();
        require(bytes.size() <= options_.maxFileBytes && total <= options_.maxTotalBytes, "Inline settings exceed byte limit", ErrorCode::ResourceLimit);
        add("flagSettings", {}, options_.workingDirectory, options_.inlineSettings, std::string(iiFileProvider::native::sha256(bytes)));
    }
    if (!options_.managedDirectory.empty()) {
        file("policySettings", options_.managedDirectory + "/managed-settings.json", options_.managedDirectory);
        for(const auto& path:fragments(options_.managedDirectory,options_.maxFiles,token)) file("policySettings",path,options_.managedDirectory,true);
    }
    if(!runtime.permissions.empty())add("session",{},options_.workingDirectory,{{"permissions",runtime.permissions}});
    PermissionSettingsSnapshot result; ii::json::Object merged, managed;
    for (const auto& layer : layers) {
        merged = merge(merged, layer.data);
        if (layer.source == "policySettings") managed = merge(managed, layer.data);
        result.sources.push_back(ii::json::Object{{"source", layer.source}, {"path", layer.path}, {"root_directory", layer.root}, {"sha256", layer.sha}});
        for (auto i = layer.data.begin(); i != layer.data.end(); ++i)
            if (i->first != "permissions" && i->first != "allowManagedPermissionRulesOnly" && i->first != "$schema")
                result.unsupportedFeatures.push_back(i->first);
    }
    result.managedRulesOnly = managed.field("allowManagedPermissionRulesOnly").flag();
    const auto permissions = merged.field("permissions").object();
    result.bypassDisabled = permissions.field("disableBypassPermissionsMode") == "disable";
    std::vector<PermissionMode> modes;
    if(runtime.mode)modes.push_back(*runtime.mode);
    if (options_.modeOverride) modes.push_back(*options_.modeOverride);
    if (permissions.contains("defaultMode")) modes.push_back(parseMode(permissions["defaultMode"].text()));
    modes.push_back(options_.fallbackMode); modes.push_back(PermissionMode::Default);
    for (const auto mode : modes) if (mode != PermissionMode::Bypass || !result.bypassDisabled) { result.mode = mode; break; }
    for (auto i = permissions.begin(); i != permissions.end(); ++i) {
        if (!std::set<std::string>{"allow", "deny", "ask", "defaultMode", "disableBypassPermissionsMode", "disableAutoMode", "additionalDirectories"}.contains(i->first))
            result.unsupportedFeatures.push_back("permissions." + i->first);
    }
    auto absoluteDirectory=[&](std::string input) {
        if(input.starts_with('~')) {
            require((input=="~"||input.starts_with("~/"))&&!options_.homeDirectory.empty(),"Additional directory home expansion requires an explicit homeDirectory");
            input=input=="~"?options_.homeDirectory:iiFileProvider::fsio::PathInfo(options_.homeDirectory).join(input.substr(2));
        }
        return iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::path(input).is_absolute()?input:iiFileProvider::fsio::PathInfo(options_.workingDirectory).join(input)).lexically_normal());
    };
    std::set<std::string> runtimeDirectories;
    for(const auto& input:runtime.permissions.field("additionalDirectories").array())runtimeDirectories.insert(absoluteDirectory(input.text()));
    if(runtime.cliDirectories)for(const auto& input:*runtime.cliDirectories)runtimeDirectories.insert(absoluteDirectory(input));
    result.workingDirectories={options_.workingDirectory};std::set<std::string> directoryInputs,activeBindings,activeRuntime;
    auto directory=[&](const std::string& input,const std::string& source,const std::string& authority,bool ephemeral=false,bool visible=true) {
        token.throwIfCancelled();
        require(input.size()<=4096&&!input.contains('\0')&&!input.contains("://"),"Invalid additional directory path");
        const bool duplicate=directoryInputs.contains(input);
        if(!duplicate&&visible) {
            require(directoryInputs.size()<options_.maxDirectories,"Too many additional directories",ErrorCode::ResourceLimit);
            directoryInputs.insert(input);
        }
        ii::json::Object entry{{"input",input},{"source",source}};
        if(ii::core::trim_ascii(input).empty()) { entry["status"]="empty";if(!duplicate&&visible)result.additionalDirectories.push_back(entry);return; }
        const auto path=absoluteDirectory(input);auto& targets=ephemeral?runtimeTargets:directoryTargets;
        const auto bindingKey=options_.workingDirectory+'\0'+authority+'\0'+input;(ephemeral?activeRuntime:activeBindings).insert(bindingKey);
        const iiFileProvider::fsio::PathInfo info(path);const auto canonical=info.canonical();entry["path"]=path;
        if(canonical.empty()||!info.exists())entry["status"]="not_found";
        else if(!info.directory())entry["status"]="not_directory";
        else {
            // A source's directory grant stays bound to its first resolved target.
            // A changed settings digest is new host authority; a changed symlink is not.
            auto bound=agent_text::lookup(targets,bindingKey);
            if(bound.empty()) {bound=canonical;targets.insert_or_assign(bindingKey,bound);}
            entry["canonical_path"]=bound;
            if(bound!=canonical)entry["observed_canonical_path"]=canonical;
            auto covered=[&](const std::string& value) {return std::any_of(result.workingDirectories.cbegin(),result.workingDirectories.cend(),[&](const auto& root) {
                return value==root||value.starts_with(root.ends_with('/')?root:root+'/');
            });};
            const bool already=covered(path)&&covered(bound);
            const bool removed=runtime.removedDirectories.contains(path);
            entry["status"]=removed?"removed":bound!=canonical?"target_changed":already?"already_covered":"active";
            if(!already&&!removed&&visible) {result.workingDirectories.push_back(path);result.workingDirectories.push_back(bound);agent_text::unique(result.workingDirectories);}
        }
        // Deduplicate inspection entries, never the authority bindings: removing
        // one settings source must not make an existing CLI grant bind anew.
        if(!duplicate&&visible)result.additionalDirectories.push_back(entry);
    };
    // Directory arrays are merged independently of the managed-only tool-rule filter.
    for(const auto& layer:layers)
        for(const auto& value:layer.data.field("permissions").object().field("additionalDirectories").array())
            directory(value.text(),layer.source,layer.source=="session"?std::string("session"):layer.source+'\0'+layer.path+'\0'+layer.sha,
                layer.source=="session",layer.source=="session"||!runtimeDirectories.contains(absoluteDirectory(value.text())));
    for(const auto& value:options_.additionalDirectories)directory(value,"cliArg","cliArg",false,!runtime.cliDirectories&&!runtimeDirectories.contains(absoluteDirectory(value)));
    if(runtime.cliDirectories)for(const auto& value:*runtime.cliDirectories)directory(value,"cliArg","cliArg",true);
    for(auto i=directoryTargets.begin();i!=directoryTargets.end();)
        if(i->first.starts_with(options_.workingDirectory+'\0')&&!activeBindings.contains(i->first))i=directoryTargets.erase(i);else ++i;
    for(auto i=runtimeTargets.begin();i!=runtimeTargets.end();)
        if(i->first.starts_with(options_.workingDirectory+'\0')&&!activeRuntime.contains(i->first))i=runtimeTargets.erase(i);else ++i;
    for (const auto& layer : layers) {
        if (result.managedRulesOnly && layer.source != "policySettings") continue;
        const auto p = layer.data.field("permissions").object();
        for (auto behavior : {PermissionBehavior::Allow, PermissionBehavior::Deny, PermissionBehavior::Ask}) {
            std::vector<std::string> values; for (const auto& value : p.field(behaviorName(behavior)).array()) values.push_back(value.text());
            for (const auto& value : parsePermissionRules(values)) result.rules.push_back({value, behavior, layer.source, layer.root, options_.homeDirectory, true});
        }
    }
    if (!result.managedRulesOnly) for(auto rule:runtime.cliRules.value_or(cliRules_)) { rule.source="cliArg";result.rules.push_back(std::move(rule)); }
    for(auto rule:hostRules_) { rule.source="host";result.rules.push_back(std::move(rule)); }
    // Ordinary edit grants cannot rewrite the authority that grants them.
    // An embedding host's interactive approval callback can approve this Ask;
    // standalone DontAsk hosts deny it. Existing explicit denies still win.
    for(const auto& name:{"settings.json","settings.local.json",".settings.json.iillm-permissions.lock",".settings.local.json.iillm-permissions.lock",".settings.json.*.tmp",".settings.local.json.*.tmp"})
        result.rules.push_back({"Edit(//**/.claude/"+std::string(name)+")",PermissionBehavior::Ask,"host.settingsProtection",options_.workingDirectory,options_.homeDirectory,true});
    for(const auto& layer:layers)if(!layer.path.empty()) {
        auto path=layer.path;agent_text::substitute(agent_text::substitute(agent_text::substitute(path,"\\","\\\\"),"(","\\("),")","\\)");
        for(const auto& tool:{"Write","Edit"})result.rules.push_back({std::string(tool)+'('+path+')',PermissionBehavior::Ask,"host.settingsProtection"});
        const auto lockPath=iiFileProvider::fsio::PathInfo(layer.path).parent()+"/."+iiFileProvider::fsio::PathInfo(layer.path).name()+".iillm-permissions.lock";
        auto escaped=lockPath;agent_text::substitute(agent_text::substitute(agent_text::substitute(escaped,"\\","\\\\"),"(","\\("),")","\\)");
        for(const auto& tool:{"Write","Edit"})result.rules.push_back({std::string(tool)+'('+escaped+')',PermissionBehavior::Ask,"host.settingsProtection"});
    }
    agent_text::unique(result.unsupportedFeatures);
    RulePolicy(result.mode, result.rules);state_->targets=std::move(directoryTargets);runtime.targets=std::move(runtimeTargets);return result;
}
PermissionDecision SettingsPermissionPolicy::decide(const ToolDefinition& tool, const ii::json::Object& args, const ToolContext& context) const {
    if(auto scoped=workspacePolicy(context))return scoped->decide(tool,args,context);
    require(iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical() == options_.workingDirectory, "Permission settings workspace mismatch");
    const auto current = sessionSnapshot(context);
    for (const auto& feature : current.unsupportedFeatures) if (feature.starts_with("permissions."))
        throw Error(ErrorCode::RuntimeUnavailable, "Unsupported permission settings feature: " + feature);
    auto scoped=context;scoped.workingDirectories=current.workingDirectories;scoped.workingDirectories.append_range(PermissionPolicy::workingDirectories(context));
    agent_text::unique(scoped.workingDirectories);
    return RulePolicy(current.mode, current.rules).decide(tool, args, scoped);
}
std::vector<std::string> SettingsPermissionPolicy::workingDirectories(const ToolContext& context) const {
    if(auto scoped=workspacePolicy(context))return scoped->workingDirectories(context);
    require(iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical() == options_.workingDirectory, "Permission settings workspace mismatch");
    const auto current=sessionSnapshot(context);
    for(const auto& feature:current.unsupportedFeatures)if(feature.starts_with("permissions."))
        throw Error(ErrorCode::RuntimeUnavailable,"Unsupported permission settings feature: "+feature);
    auto paths=current.workingDirectories;paths.append_range(PermissionPolicy::workingDirectories(context));agent_text::unique(paths);return paths;
}
ii::json::Object SettingsPermissionPolicy::describe(const ToolContext& context) const {
    if(auto scoped=workspacePolicy(context))return scoped->describe(context);
    require(iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical() == options_.workingDirectory, "Permission settings workspace mismatch");
    auto current=sessionSnapshot(context);if(context.permissionMode)current.mode=*context.permissionMode;
    return current.toJson();
}
namespace {
std::string normalizedRule(std::string value) {
    const auto parsed=parsePermissionRules({value});require(parsed.size()==1,"Permission update requires one rule");value=parsed.front();
    for(std::string_view suffix:{"(*)","()"})if(value.ends_with(suffix)&&!value.substr(0,value.size()-suffix.size()).contains('('))value.erase(value.size()-(suffix.size()));
    return value;
}
std::string updateRule(const ii::json::Object& value) {
    const auto tool=value["toolName"].text();
    require(!tool.contains('(')&&!tool.contains(')')&&parsePermissionRules({tool})==std::vector<std::string>{tool},"Invalid permission update tool name");
    auto content=value["ruleContent"].text();if(content.empty()||content=="*")return tool;
    agent_text::substitute(agent_text::substitute(agent_text::substitute(content,"\\","\\\\"),"(","\\("),")","\\)");return normalizedRule(tool+'('+content+')');
}
std::vector<std::string> strings(const ii::json::Array& values){std::vector<std::string> result;for(const auto& value:values)result.push_back(value.text());return result;}
void checkUpdateContext(const PermissionSettingsOptions& options,const ToolContext& context) {
    context.cancellation.throwIfCancelled();
    require(!context.sessionId.empty()&&context.sessionId.size()<=512&&!context.sessionId.contains('\0'),"Permission updates require a session identity");
    require(iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical()==options.workingDirectory,"Permission settings workspace mismatch");
}
}
void SettingsPermissionPolicy::applyUpdates(const ii::json::Array& updates,const ToolContext& context) const {
    if(auto scoped=workspacePolicy(context)){scoped->applyUpdates(updates,context);return;}
    checkUpdateContext(options_,context);detail::validatePermissionUpdates(updates);if(updates.empty())return;
    std::lock_guard guard(state_->mutex);
    require(state_->sessions.contains(context.sessionId)||state_->sessions.size()<options_.maxRuntimeSessions,"Permission runtime session limit reached",ErrorCode::ResourceLimit);
    auto candidate=agent_text::lookup(state_->sessions,context.sessionId);const auto initial=snapshotLocked(context,candidate,{});
    for(const auto& feature:initial.unsupportedFeatures)if(feature.starts_with("permissions."))throw Error(ErrorCode::RuntimeUnavailable,"Unsupported permission settings feature: "+feature);
    auto absolute=[&](std::string input) {
        require(!ii::core::trim_ascii(input).empty()&&input.size()<=4096&&!input.contains('\0')&&!input.contains("://"),"Invalid permission update directory");
        if(input.starts_with('~')) {
            require((input=="~"||input.starts_with("~/"))&&!options_.homeDirectory.empty(),"Additional directory home expansion requires an explicit homeDirectory");
            input=input=="~"?options_.homeDirectory:iiFileProvider::fsio::PathInfo(options_.homeDirectory).join(input.substr(2));
        }
        return iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::path(input).is_absolute()?input:iiFileProvider::fsio::PathInfo(options_.workingDirectory).join(input)).lexically_normal());
    };
    struct Target {std::string root,destination;std::unique_ptr<detail::PermissionSettingsFile> file;};
    std::map<std::string,Target> targets;std::map<std::string,std::string> paths;
    // Resolve and validate every destination before opening any file for write.
    for(const auto& value:updates) {
        const auto update=value.object();const auto destination=update["destination"].text();std::string path,root;
        if(destination=="userSettings") {
            require(std::ranges::contains(options_.enabledSources, "user")&&!options_.userDirectory.empty(),"Permission update destination is disabled: userSettings");
            root=options_.userDirectory;path=root+"/settings.json";
        } else if(destination=="projectSettings"||destination=="localSettings") {
            const bool project=destination=="projectSettings";require(std::ranges::contains(options_.enabledSources, project?"project":"local"),"Permission update destination is disabled: "+destination);
            root=options_.workingDirectory;path=root+(project?"/.claude/settings.json":"/.claude/settings.local.json");
        }
        if(update["type"]=="setMode"&&update["mode"]=="bypassPermissions")require(!initial.bypassDisabled,"Managed policy disables bypass permissions");
        for(const auto& rule:update["rules"].array())(void)updateRule(rule.object());
        for(const auto& directory:update["directories"].array())(void)absolute(directory.text());
        if(path.empty())continue;
        require(!targets.contains(path)||targets.at(path).destination==destination,"Permission destinations refer to the same file");
        targets.try_emplace(path,Target{root,destination,{}});paths[destination]=path;
    }
    std::map<std::string,ii::json::Object> proposed;
    for(auto& [path,target]:targets) {
        target.file=std::make_unique<detail::PermissionSettingsFile>(target.root,path,options_.maxFileBytes,options_.updateLockTimeoutMs,context.cancellation);
        ii::json::Object data;
        if(target.file->bytes()&&!ii::core::trim_ascii(*target.file->bytes()).empty()) {
            const auto document=ii::json::read_document(*target.file->bytes()).value_or(ii::json::Item{});
            require(document.is_object(),"Settings file must contain a JSON object");data=document.object();
        }
        validate(data);proposed[path]=data;
    }
    for(const auto& value:updates) {
        context.cancellation.throwIfCancelled();const auto update=value.object();
        const auto type=update["type"].text(),destination=update["destination"].text(),behavior=update["behavior"].text();
        const auto filePath=agent_text::lookup(paths,destination);auto permissions=filePath.empty()?candidate.permissions:proposed[filePath]["permissions"].object();
        if(type.ends_with("Rules")) {
            const auto flag=behavior=="allow"?PermissionBehavior::Allow:behavior=="deny"?PermissionBehavior::Deny:PermissionBehavior::Ask;
            std::vector<std::string> wanted;for(const auto& item:update["rules"].array()){const auto rule=updateRule(item.object());if(!std::ranges::contains(wanted, rule))wanted.push_back(rule);}
            if(destination=="cliArg") {
                auto cli=candidate.cliRules.value_or(cliRules_);
                std::erase_if(cli,[&](const PermissionRule& rule){return rule.behavior==flag&&(type=="replaceRules"||(type=="removeRules"&&std::ranges::contains(wanted, normalizedRule(rule.toolPattern))));});
                if(type!="removeRules")for(const auto& rule:wanted) {
                    const bool exists=std::any_of(cli.cbegin(),cli.cend(),[&](const auto& r){return r.behavior==flag&&normalizedRule(r.toolPattern)==rule;});
                    if(!exists)cli.push_back({rule,flag,"cliArg",options_.workingDirectory,options_.homeDirectory,true});
                }
                candidate.cliRules=std::move(cli);
            } else {
                auto previous=parsePermissionRules(strings(permissions[behavior].array()));for(auto& rule:previous)rule=normalizedRule(rule);agent_text::unique(previous);
                if(type=="replaceRules")previous=wanted;
                else if(type=="removeRules")std::erase_if(previous,[&](const std::string& rule){return std::ranges::contains(wanted, rule);});
                else for(const auto& rule:wanted)if(!std::ranges::contains(previous,rule))previous.push_back(rule);
                permissions[behavior]=ii::json::string_array(previous);
            }
        } else if(type=="setMode") {
            candidate.mode=parseMode(update["mode"].text());if(!filePath.empty())permissions["defaultMode"]=update["mode"];
        } else {
            std::vector<std::string> wanted;for(const auto& item:update["directories"].array()){const auto path=absolute(item.text());if(!std::ranges::contains(wanted, path))wanted.push_back(path);}
            auto previous=destination=="cliArg"?candidate.cliDirectories.value_or(options_.additionalDirectories):strings(permissions["additionalDirectories"].array());
            if(destination=="cliArg"&&!candidate.cliDirectories)for(const auto& input:previous) {
                const auto prefix=options_.workingDirectory+'\0'+"cliArg"+'\0';const auto key=prefix+input;
                if(state_->targets.contains(key))candidate.targets[prefix+absolute(input)]=state_->targets[key];
            }
            if(destination=="cliArg")for(auto& path:previous)path=absolute(path);
            if(type=="addDirectories")for(const auto& path:wanted) {
                std::erase_if(previous,[&](const std::string& old){return absolute(old)==path;});previous.push_back(path);candidate.removedDirectories.erase(path);
                // This explicit new grant may bind to a newly selected target.
                for(auto it=candidate.targets.begin();it!=candidate.targets.end();)
                    if(it->first.starts_with(options_.workingDirectory+'\0'+destination+'\0')&&absolute(agent_text::segment(it->first,'\0',2))==path)it=candidate.targets.erase(it);else ++it;
            } else {
                std::erase_if(previous,[&](const std::string& old){return std::ranges::contains(wanted, absolute(old));});
                for(const auto& path:wanted)candidate.removedDirectories.insert(path);
            }
            if(destination=="cliArg")candidate.cliDirectories=std::move(previous);
            else permissions["additionalDirectories"]=ii::json::string_array(previous);
        }
        if(!filePath.empty()) {auto document=proposed[filePath];document["permissions"]=permissions;validate(document);proposed[filePath]=document;}
        else if(destination=="session")candidate.permissions=std::move(permissions);
    }
    std::int64_t runtimeBytes=ii::json::serialize(candidate.permissions).size();
    if(candidate.cliRules)for(const auto& rule:*candidate.cliRules)runtimeBytes+=rule.toolPattern.size()*2;
    if(candidate.cliDirectories)for(const auto& directory:*candidate.cliDirectories)runtimeBytes+=ii::core::utf16_units(directory)*2;
    for(const auto& directory:candidate.removedDirectories)runtimeBytes+=ii::core::utf16_units(directory)*2;
    require(runtimeBytes<=options_.maxFileBytes&&candidate.removedDirectories.size()<=options_.maxDirectories,"Permission runtime exceeds limit",ErrorCode::ResourceLimit);
    for(const auto& [_,data]:proposed)require(ii::json::serialize(data).size()<=options_.maxFileBytes,"Updated permission settings exceed file limit",ErrorCode::ResourceLimit);
    const auto previousTargets=state_->targets;std::vector<std::string> committed;
    try {
        // Preflight the complete effective policy under the same in-process lock.
        // No persistent document is changed until every proposed layer validates.
        const auto effective=snapshotLocked(context,candidate,proposed);
        if(candidate.mode==PermissionMode::Bypass)require(!effective.bypassDisabled,"Managed policy disables bypass permissions");
        context.cancellation.throwIfCancelled();
        // Once publication starts, finish the admitted batch despite cancellation.
        // Files are individually atomic; an I/O failure can still leave a prefix.
        for(auto& [path,target]:targets){target.file->commit(ii::json::serialize(proposed[path]));committed.push_back(target.destination);}
        state_->sessions[context.sessionId]=std::move(candidate);
    } catch(const Error& error) {
        state_->targets=previousTargets;
        throw Error(error.code(),std::string(error.what())+(committed.empty()?std::string():"; already committed: "+ii::core::join_fields(committed, ", ")));
    } catch(...) {state_->targets=previousTargets;throw;}
}
void SettingsPermissionPolicy::inheritSession(const ToolContext& parent,const ToolContext& child) const {
    auto parentScope=workspacePolicy(parent),childScope=workspacePolicy(child);
    checkUpdateContext(parentScope?parentScope->options_:options_,parent);checkUpdateContext(childScope?childScope->options_:options_,child);if(parent.sessionId==child.sessionId)return;
    std::lock_guard guard(state_->mutex);
    if(!state_->sessions.contains(parent.sessionId)){state_->sessions.erase(child.sessionId);return;}
    require(state_->sessions.contains(child.sessionId)||state_->sessions.size()<options_.maxRuntimeSessions,"Permission runtime session limit reached",ErrorCode::ResourceLimit);
    state_->sessions[child.sessionId]=agent_text::lookup(state_->sessions,parent.sessionId);
}
void SettingsPermissionPolicy::forgetSession(const ToolContext& context) const {
    if(auto scoped=workspacePolicy(context)){scoped->forgetSession(context);return;}
    checkUpdateContext(options_,context);std::lock_guard guard(state_->mutex);state_->sessions.erase(context.sessionId);
}
ii::json::Object PermissionSettingsSnapshot::toJson() const {
    ii::json::Array entries;
    for (const auto& rule : rules) entries.push_back(ii::json::Object{{"rule", rule.toolPattern}, {"behavior", behaviorName(rule.behavior)},
        {"source", rule.source}, {"root_directory", rule.rootDirectory}, {"settings_syntax", rule.settingsSyntax}});
    return {{"provider","settings"},{"inspection_supported",true},{"mode", modeName(mode)}, {"managed_rules_only", managedRulesOnly}, {"bypass_disabled", bypassDisabled},
        {"rules", entries}, {"sources", sources}, {"unsupported_features", ii::json::string_array(unsupportedFeatures)},
        {"working_directories",ii::json::string_array(workingDirectories)},{"additional_directories",additionalDirectories}};
}
}
