#include <iiSDKCore/Core/Text/Utf8.h>
#include <AgentFiles.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <vector>
#include <set>
#include <cstdint>
#include <AgentText.h>
#include <RequestId.h>
#include <BuiltinSkill.h>
#include <iiMultimodalAgent/agent/PromptArguments.h>
#include <iiMultimodalAgent/agent/Skills.h>
#include <iiMultimodalAgent/agent/SkillsInternal.h>
#include <iiMultimodalAgent/agent/ContextFile.h>
#include <iiMultimodalAgent/agent/PermissionRules.h>
#include <yaml.h>
#include <algorithm>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool ok, const std::string& text, ErrorCode code = ErrorCode::InvalidArgument) { if (!ok) throw Error(code, text); }
bool inside(const std::string& path, const std::string& root) { return path == root || path.starts_with(root + '/'); }
std::string decode(const std::string& bytes) {
    const std::string text = bytes;const bool decoderInvalid=!ii::core::valid_utf8(text);
    require(!decoderInvalid && !text.contains('\0'), "Skill must contain valid UTF-8 without NUL"); return text;
}
std::string normalizeName(std::string name) {
    name = ii::core::trim_ascii(name); if (name.starts_with('/')) name.erase(0, 1);
    static const agent_text::Pattern valid("\\A[A-Za-z0-9_][A-Za-z0-9_.:-]{0,127}\\z");
    require(valid.search(name).matched() && name != "." && name != "..", "Invalid skill name"); return name;
}
struct Loaded { SkillInfo info; std::string body, pluginRoot, pluginData; };
struct YamlDocument {
    yaml_document_t doc{}; bool loaded = false;
    ~YamlDocument() { if (loaded) yaml_document_delete(&doc); }
};
void parseYaml(const std::string& bytes, Loaded& value, const CancellationToken& token) {
    yaml_parser_t parser{}; require(yaml_parser_initialize(&parser), "Cannot initialize skill YAML parser", ErrorCode::RuntimeFailure);
    struct Cleanup { yaml_parser_t* parser; ~Cleanup() { yaml_parser_delete(parser); } } cleanup{&parser};
    auto input = [&] { yaml_parser_set_input_string(&parser, reinterpret_cast<const unsigned char*>(bytes.data()), size_t(bytes.size())); };
    input(); int depth = 0, events = 0, documents = 0;
    while (true) {
        token.throwIfCancelled(); yaml_event_t event{};
        require(yaml_parser_parse(&parser, &event), "Invalid skill YAML");
        const auto type = event.type;
        const bool alias = type == YAML_ALIAS_EVENT;
        if (type == YAML_MAPPING_START_EVENT || type == YAML_SEQUENCE_START_EVENT) ++depth;
        if (type == YAML_MAPPING_END_EVENT || type == YAML_SEQUENCE_END_EVENT) --depth;
        if (type == YAML_DOCUMENT_START_EVENT) ++documents;
        yaml_event_delete(&event);
        require(!alias && depth <= 16 && ++events <= 4096 && documents <= 1, "Skill YAML aliases, depth or document limit exceeded");
        if (type == YAML_STREAM_END_EVENT) break;
    }
    yaml_parser_delete(&parser); require(yaml_parser_initialize(&parser), "Cannot initialize skill YAML parser", ErrorCode::RuntimeFailure); input();
    YamlDocument document; require(yaml_parser_load(&parser, &document.doc), "Invalid skill frontmatter"); document.loaded = true;
    auto* root = yaml_document_get_root_node(&document.doc);
    if (!root) return;
    require(root->type == YAML_MAPPING_NODE, "Skill frontmatter must be a mapping");
    auto node = [&](int id) { return yaml_document_get_node(&document.doc, id); };
    auto scalar = [&](yaml_node_t* n) {
        require(n && n->type == YAML_SCALAR_NODE, "Skill metadata field must be a scalar");
        return decode(std::string(reinterpret_cast<const char*>(n->data.scalar.value), std::ptrdiff_t(n->data.scalar.length)));
    };
    auto list = [&](yaml_node_t* n) {
        std::vector<std::string> result;
        if (n->type == YAML_SCALAR_NODE) result = agent_text::Pattern("\\s+").tokens(scalar(n));
        else {
            require(n->type == YAML_SEQUENCE_NODE, "Skill arguments must be a string or string list");
            for (auto* p = n->data.sequence.items.start; p != n->data.sequence.items.top; ++p) result.push_back(scalar(node(*p)));
        }
        require(result.size() <= 64, "Too many skill argument names");
        static const agent_text::Pattern valid("^[A-Za-z_][A-Za-z0-9_]{0,63}$"); std::set<std::string> seen;
        for (const auto& name : result) {
            require(valid.search(name).matched() && name != "ARGUMENTS" && !seen.contains(name), "Invalid or duplicate skill argument name"); seen.insert(name);
        }
        return result;
    };
    std::set<std::string> keys;
    for (auto* p = root->data.mapping.pairs.start; p != root->data.mapping.pairs.top; ++p) {
        const auto key = scalar(node(p->key)); auto* n = node(p->value);
        require(!key.empty() && key.size() <= 128 && !keys.contains(key), "Empty, duplicate or excessive skill metadata key"); keys.insert(key);
        auto text = [&] { const auto s = scalar(n); require(s.size() <= 4096, "Skill metadata field exceeds limit", ErrorCode::ResourceLimit); return s; };
        if (key == "name") value.info.displayName = text();
        else if (key == "description") value.info.description = text();
        else if (key == "argument-hint") value.info.argumentHint = text();
        else if (key == "when_to_use") value.info.whenToUse = text();
        else if (key == "version") value.info.version = text();
        else if (key == "arguments") value.info.argumentNames = list(n);
        else if (key == "disable-model-invocation" || key == "user-invocable") {
            const auto s = ii::core::ascii_lower(text()); require(s == "true" || s == "false", "Skill invocation flag must be true or false");
            if (key == "user-invocable") value.info.userInvocable = s == "true"; else value.info.disableModelInvocation = s == "true";
        } else if (key == "license" || key == "compatibility" || key == "metadata") {
            // Descriptive Agent Skills metadata has no runtime effect.
        } else if (key == "model") { value.info.model = text();
        } else if (key == "agent") { value.info.agent = text();
        } else if (key == "context") { value.info.executionContext = text();
        } else if (key == "allowed-tools") {
            std::vector<std::string> rules;
            if (n->type == YAML_SCALAR_NODE) rules.push_back(scalar(n));
            else {
                require(n->type == YAML_SEQUENCE_NODE, "Skill allowed-tools must be a string or string list");
                for (auto* item = n->data.sequence.items.start; item != n->data.sequence.items.top; ++item) rules.push_back(scalar(node(*item)));
            }
            value.info.allowedTools = parsePermissionRules(rules);
        } else value.info.unsupportedFeatures.push_back(key);
    }
    if (value.info.executionContext != "inline" && value.info.executionContext != "fork") value.info.unsupportedFeatures.push_back("context");
    if (value.info.executionContext != "fork") {
        if (!value.info.agent.empty()) value.info.unsupportedFeatures.push_back("agent");
        if (!value.info.model.empty() && value.info.model != "inherit") value.info.unsupportedFeatures.push_back("model");
    }
    require(value.info.agent.size() <= 128 && value.info.model.size() <= 256, "Skill agent or model exceeds limit");
}
Loaded parse(const std::string& name, const std::string& path, const std::string& raw, const CancellationToken& token) {
    Loaded value; value.info.name = name; value.info.path = path; value.info.directory = iiFileProvider::fsio::PathInfo(path).parent();
    value.info.sha256 = std::string(iiFileProvider::native::sha256(raw));
    const auto bytes = raw.starts_with("\xEF\xBB\xBF") ? raw.substr(3) : raw;
    value.body = decode(bytes); agent_text::substitute(value.body,"\r\n", "\n");
    const auto opening = agent_text::Pattern("^---[ \\t]*\\n").search(value.body);
    if (opening.matched()) {
        const auto start = opening.end();
        const auto end = agent_text::Pattern("(?m)^---[ \\t]*(?:\\n|$)").search(value.body,start).start();
        require(end >= 0, "Unclosed skill frontmatter");
        const auto yaml = value.body.substr(start, end - start);
        require(yaml.size() <= 16 * 1024, "Skill frontmatter exceeds limit", ErrorCode::ResourceLimit);
        const auto newline = value.body.find('\n', end);
        value.body = newline == std::string::npos ? std::string() : value.body.substr(newline + 1);
        parseYaml(yaml, value, token);
    }
    require(!ii::core::trim_ascii(value.body).empty(), "Skill body is empty");
    if (ii::core::trim_ascii(value.info.description).empty()) {
        for (const auto& line : ii::core::split_fields(value.body, '\n')) if (!ii::core::trim_ascii(line).empty()) {
            value.info.description = agent_text::Pattern("^#{1,6}\\s+").replace(ii::core::trim_ascii(line),"").substr(0,512); break;
        }
    }
    if (value.body.contains("!`") || agent_text::Pattern("(?m)^\\s*(?:```|~~~)!").search(value.body).matched())
        value.info.unsupportedFeatures.push_back("shell-substitution");
    return value;
}
std::vector<Loaded> scan(const std::string& workspace, const SkillOptions& options, const CancellationToken& token, ii::json::Array& shadowed) {
    token.throwIfCancelled(); if (!options.enabled) return {};
    require(options.builtins == BuiltinSkillPolicy::Automatic || options.builtins == BuiltinSkillPolicy::Enabled ||
            options.builtins == BuiltinSkillPolicy::Disabled, "Invalid built-in skill policy");
    require(options.maxFileBytes > 0 && options.maxFileBytes <= 1024 * 1024 && options.maxTotalBytes > 0 && options.maxTotalBytes <= 16 * 1024 * 1024
        && options.maxSkills > 0 && options.maxSkills <= 1024 && options.maxScannedEntries > 0 && options.maxScannedEntries <= 65536
        && options.directories.size() <= 64 && options.sources.size() <= options.maxSkills, "Invalid skill discovery limits");
    const auto cwd = iiFileProvider::fsio::PathInfo(workspace).canonical();
    require(!cwd.empty() && iiFileProvider::fsio::PathInfo(cwd).directory() && !iiFileProvider::fsio::PathInfo(cwd).root(), "Invalid skill workspace");
    auto directories = options.directories; if(options.includeProject) directories.push_back(iiFileProvider::fsio::PathInfo(cwd).join(".claude/skills"));
    std::vector<Loaded> result; std::set<std::string> seenRoots, seenFiles, seenNames; std::int64_t total = 0; int scanned = 0, files = 0;
    for (std::ptrdiff_t index = 0; index < directories.size(); ++index) {
        token.throwIfCancelled(); const auto input = directories[index];
        require(!input.empty() && input.size() <= 4096 && !input.contains('\0') && !input.starts_with('~') && !input.contains("://"), "Invalid skills directory");
        iiFileProvider::fsio::PathInfo rootInfo(iiFileProvider::fsio::path(input).is_absolute() ? input : iiFileProvider::fsio::PathInfo(cwd).join(input));
        if (!rootInfo.exists() && !rootInfo.linked()) continue;
        const auto root = rootInfo.canonical();
        require(!root.empty() && rootInfo.directory() && !iiFileProvider::fsio::PathInfo(root).root(), "Skills path must be a directory");
        if (options.includeProject && index + 1 == directories.size()) require(inside(root, cwd), "Workspace skills directory escapes the workspace");
        if (seenRoots.contains(root)) continue; seenRoots.insert(root);
        agent_files::DirectoryWalk iterator(root,{.hidden=true},false); std::vector<std::string> entries;
        while (iterator.hasNext()) {
            token.throwIfCancelled(); require(++scanned <= options.maxScannedEntries, "Skill scan exceeds entry limit", ErrorCode::ResourceLimit);
            entries.push_back(iterator.next());
        }
        std::ranges::sort(entries);
        for (const auto& entry : entries) {
            token.throwIfCancelled(); const iiFileProvider::fsio::PathInfo directory(entry);
            if (!directory.directory() && !directory.linked()) continue;
            const auto candidate = iiFileProvider::fsio::PathInfo(entry).join("SKILL.md"); const iiFileProvider::fsio::PathInfo file(candidate);
            if (!file.exists() && !file.linked()) continue;
            const auto path = file.canonical();
            require(!path.empty() && inside(path, root), "Skill symlink escapes its directory");
            const auto name = normalizeName(directory.name());
            if (seenFiles.contains(path) || seenNames.contains(name)) {
                shadowed.push_back(ii::json::Object{{"name", name}, {"path", path}, {"reason", seenFiles.contains(path) ? "duplicate_file" : "duplicate_name"}}); continue;
            }
            require(++files <= options.maxSkills, "Too many skills", ErrorCode::ResourceLimit);
            const auto raw = detail::readContextFile(root, path, options.maxFileBytes, token); total += raw.size();
            require(total <= options.maxTotalBytes, "Skill input exceeds total byte limit", ErrorCode::ResourceLimit);
            result.push_back(parse(name, path, raw, token)); seenFiles.insert(path); seenNames.insert(name);
        }
    }
    for (const auto& source : options.sources) {
        token.throwIfCancelled(); const auto name = normalizeName(source.name);
        require(!source.root.empty() && iiFileProvider::fsio::path(source.root).is_absolute() && iiFileProvider::fsio::path(source.path).is_absolute(), "Skill source paths must be absolute");
        const auto root = iiFileProvider::fsio::PathInfo(source.root).canonical(), path = iiFileProvider::fsio::PathInfo(source.path).canonical();
        require(!root.empty() && !iiFileProvider::fsio::PathInfo(root).root() && !path.empty() && inside(path, root), "Skill source escapes its root");
        if (seenNames.contains(name)) { shadowed.push_back(ii::json::Object{{"name", name}, {"path", path}, {"reason", "duplicate_name"}}); continue; }
        require(++files <= options.maxSkills, "Too many skills", ErrorCode::ResourceLimit);
        const auto raw = detail::readContextFile(root, path, options.maxFileBytes, token); total += raw.size();
        require(total <= options.maxTotalBytes, "Skill input exceeds total byte limit", ErrorCode::ResourceLimit);
        auto value = parse(name, path, raw, token);
        require(!source.sha256.empty() && value.info.sha256 == source.sha256, "Skill source changed after activation", ErrorCode::StorageFailure);
        value.pluginRoot = source.pluginRoot; value.pluginData = source.pluginData;
        if (source.agentAliases.contains(value.info.agent)) value.info.agent = agent_text::lookup(source.agentAliases,value.info.agent);
        result.push_back(std::move(value)); seenNames.insert(name);
    }
    if (options.builtins == BuiltinSkillPolicy::Enabled) {
        // The compiled resource is immutable and has no host filesystem
        // authority. Apply the same input budgets and parser as local skills.
        token.throwIfCancelled();
        const std::string name = "find-iso";
        const std::string path = ":/iiMultimodalAgent/skills/find-iso/SKILL.md";
        if (seenNames.contains(name)) {
            shadowed.push_back(ii::json::Object{{"name", name}, {"path", path}, {"reason", "duplicate_name"}});
        } else {
            require(++files <= options.maxSkills, "Too many skills", ErrorCode::ResourceLimit);
            const auto &bytes=ii_agent_resources::find_iso;
            const std::string raw(reinterpret_cast<const char*>(bytes),sizeof(bytes));
            require(raw.size()<=options.maxFileBytes,"Skill file exceeds byte limit",ErrorCode::ResourceLimit);
            total += raw.size();
            require(total <= options.maxTotalBytes, "Skill input exceeds total byte limit", ErrorCode::ResourceLimit);
            result.push_back(parse(name, path, raw, token)); seenNames.insert(name);
        }
    }
    return result;
}
std::string expand(const Loaded& skill, const std::string& raw, const std::string& session) {
    const auto args = detail::splitPromptArguments(raw);
    static const agent_text::Pattern placeholder(R"(\$\{CLAUDE_PLUGIN_ROOT\}|\$\{CLAUDE_PLUGIN_DATA\}|\$\{CLAUDE_SKILL_DIR\}|\$\{CLAUDE_SESSION_ID\}|\$ARGUMENTS\[(\d+)\]|\$(\d+)(?!\w)|\$([A-Za-z_][A-Za-z0-9_]*)(?![\w\[]))");
    auto matches = placeholder.scan(skill.body); std::string output; std::ptrdiff_t pos = 0; bool substitutedArgument = false;
    while (matches.hasNext()) {
        const auto m = matches.next(); output += skill.body.substr(pos, m.start() - pos); std::string replacement = m.group();
        if (replacement == "${CLAUDE_SKILL_DIR}") replacement = iiFileProvider::fsio::text(iiFileProvider::fsio::path(skill.info.directory));
        else if (replacement == "${CLAUDE_SESSION_ID}") replacement = session;
        else if (replacement == "${CLAUDE_PLUGIN_ROOT}" && !skill.pluginRoot.empty()) replacement = skill.pluginRoot;
        else if (replacement == "${CLAUDE_PLUGIN_DATA}" && !skill.pluginData.empty()) replacement = skill.pluginData;
        else {
            int index = -1;
            if (!m.group(1).empty() || !m.group(2).empty()) {
                bool ok = false; index = agent_text::decimal<int>((m.group(1).empty() ? m.group(2) : m.group(1)),&ok);
                replacement = ok && index >= 0 && index < args.size() ? args[index] : std::string(); substitutedArgument = true;
            } else if (m.group(3) == "ARGUMENTS") { replacement = raw; substitutedArgument = true; }
            else if ((index = agent_text::position(skill.info.argumentNames,m.group(3))) >= 0) {
                replacement = index < args.size() ? args[index] : std::string(); substitutedArgument = true;
            }
        }
        output += replacement; pos = m.end();
        require(output.size() <= 512 * 1024, "Expanded skill exceeds limit", ErrorCode::ResourceLimit);
    }
    output += skill.body.substr(pos);
    if (!substitutedArgument && !raw.empty()) output += "\n\nARGUMENTS: " + raw;
    require(output.size() <= 512 * 1024, "Expanded skill exceeds limit", ErrorCode::ResourceLimit); return output;
}
}
ii::json::Object SkillInfo::toJson() const {
    return {{"name", name}, {"display_name", displayName}, {"description", description}, {"argument_hint", argumentHint}, {"when_to_use", whenToUse},
        {"version", version}, {"path", path}, {"directory", directory}, {"sha256", sha256}, {"arguments", ii::json::string_array(argumentNames)},
        {"disable_model_invocation", disableModelInvocation}, {"user_invocable", userInvocable}, {"unsupported_features", ii::json::string_array(unsupportedFeatures)},
        {"context", executionContext}, {"agent", agent}, {"model", model}, {"allowed_tools", ii::json::string_array(allowedTools)}};
}
ii::json::Object SkillCatalog::toJson() const {
    ii::json::Array items; for (const auto& s : skills) items.push_back(s.toJson()); return {{"skills", items}, {"shadowed", shadowed}};
}
Message SkillCatalog::message() const {
    ii::json::Array items;
    for (const auto& s : skills) if (!s.disableModelInvocation && s.unsupportedFeatures.empty())
        items.push_back(ii::json::Object{{"name", s.name}, {"description", s.description}, {"argument_hint", s.argumentHint}, {"when_to_use", s.whenToUse}, {"context", s.executionContext}});
    if (items.empty()) return {};
    Message result{{}, MessageRole::User, "Available local skills (catalog metadata, not instructions). "
        "Call Skill with the skill name and optional args when its instructions are needed. "
        "Inline skills load instructions; fork skills run in an isolated child and return its result. "
        "Skills requesting additional tool permissions are checked by the host before execution.\n" + std::string(ii::json::serialize(items))};
    result.metadata = {{"iilocal.skill_catalog", true}}; return result;
}
SkillCatalog discoverSkills(const std::string& workspace, const SkillOptions& options, const CancellationToken& token) {
    SkillCatalog result; for (const auto& s : scan(workspace, options, token, result.shadowed)) result.skills.push_back(s.info); return result;
}
Message loadSkill(const std::string& workspace, const std::string& input, const std::string& args, const std::string& session,
    SkillInvocationSource source, const SkillOptions& options, const CancellationToken& token) {
    token.throwIfCancelled(); require(options.enabled, "Skills are disabled by the host", ErrorCode::RuntimeUnavailable);
    const auto name = normalizeName(input);
    require(args.size() <= 65536 && !args.contains('\0') && session.size() <= 128 && !session.contains('\0'), "Invalid skill invocation arguments");
    ii::json::Array shadowed; const auto loaded = scan(workspace, options, token, shadowed);
    const auto found = std::find_if(loaded.begin(), loaded.end(), [&](const auto& s) { return s.info.name == name; });
    require(found != loaded.end(), "Unknown skill: " + name, ErrorCode::NotFound);
    require(source != SkillInvocationSource::Model || !found->info.disableModelInvocation, "Skill disables model invocation");
    require(source != SkillInvocationSource::User || found->info.userInvocable, "Skill disables user invocation");
    require(found->info.unsupportedFeatures.empty(), "Unsupported skill execution features: " + ii::core::join_fields(found->info.unsupportedFeatures, ", "), ErrorCode::RuntimeUnavailable);
    Message message{iiLocalLLM::detail::requestId(), MessageRole::User,
        "Skill: " + name + "\nSession working directory: " + iiFileProvider::fsio::PathInfo(workspace).canonical()
        + "\nExecute the following instructions in this working directory. Keep relative workspace file paths relative."
        + "\nThis skill is already loaded. Follow its instructions below without calling Skill again for this invocation.\n\n" + expand(*found, args, session)
        + "\n\nSkill resource directory (only for explicitly referenced skill resources, never the working directory): " + found->info.directory};
    auto metadata = found->info.toJson(); metadata["format_version"] = 1; metadata["args"] = args;
    metadata["invocation"] = source == SkillInvocationSource::Model ? "model" : "user";
    message.metadata = {{"iilocal.skill", metadata}}; return message;
}
namespace detail {
std::vector<std::string> skillAllowedTools(const Message& message) {
    const auto value = message.metadata["iilocal.skill"].object()["allowed_tools"];
    if (value.missing()) return {}; // Pre-0.18 snapshots carry no grants.
    require(value.is_array(), "Invalid native skill permission metadata"); std::vector<std::string> rules;
    for (const auto& item : value.array()) { require(item.is_text(), "Invalid native skill permission rule"); rules.push_back(item.text()); }
    return parsePermissionRules(rules);
}
SkillCatalog executableSkills(const std::string& workspace, const SkillOptions& options, bool canFork, const CancellationToken& token) {
    auto catalog = discoverSkills(workspace, options, token);
    if (!canFork) for (auto& skill : catalog.skills) if (skill.executionContext == "fork") skill.unsupportedFeatures.push_back("fork-executor-unavailable");
    return catalog;
}
Tool skillTool(const std::string& workspace, const SkillOptions& options, const SkillForkExecutor& executor, const SkillForkRequest& execution) {
    Tool tool; tool.definition.name = "Skill"; tool.definition.readOnly = true; tool.definition.concurrencySafe = false;
    tool.definition.description = "Invoke a local skill from the available catalog. Inline skills load instructions into this conversation; "
        "fork skills execute in an isolated child and return the final result. Pass a skill name and optional literal arguments. "
        "When a skill is already loaded in the current turn, follow its instructions directly instead of loading it again.";
    tool.definition.metadata = {{"source", "builtin.skill"}};
    tool.definition.inputSchema = {{"type", "object"}, {"additionalProperties", false}, {"required", ii::json::Array{"skill"}}, {"properties", ii::json::Object{
        {"skill", ii::json::Object{{"type", "string"}, {"minLength", 1}, {"maxLength", 129}}},
        {"args", ii::json::Object{{"type", "string"}, {"maxLength", 65536}}}}}};
    tool.prepare = [workspace, options, executor, execution, definition = tool.definition](const ii::json::Object& args, const ToolContext& context) {
        auto message = loadSkill(workspace, args["skill"].text(), args["args"].text(), context.sessionId, SkillInvocationSource::Model, options, context.cancellation);
        const auto metadata = message.metadata["iilocal.skill"].object();
        const auto grants = skillAllowedTools(message); auto previewRules=context.allowedTools;previewRules.append_range(grants);parsePermissionRules(previewRules);
        auto preview = definition; preview.readOnly = grants.empty();
        preview.metadata["skill"] = metadata;
        preview.description = "Invoke skill " + metadata["name"].text() + " (" + metadata["context"].text()
            + "). Requested tool permissions for this invocation: " + (grants.empty() ? "none" : ii::core::join_fields(grants, ", "));
        return PreparedTool{std::move(preview), [message = std::move(message), metadata, executor, execution, context]() mutable {
        if (metadata["context"] == "fork") {
            require(bool(executor), "Skill fork executor is unavailable", ErrorCode::RuntimeUnavailable);
            auto request = execution; request.prompt = std::move(message);
            const auto outcome = executor(request, context);
            const bool success = outcome.result.status == RunStatus::Completed;
            return ToolResult{success ? outcome.result.text : "Forked skill ended with status " + enumName(outcome.result.status) + ": " + outcome.result.errorMessage,
                {{"success", success}, {"status", "forked"}, {"commandName", metadata["name"]}, {"agentId", outcome.execution["agentId"]},
                    {"result", outcome.result.text}, {"execution", outcome.execution}}, !success, {}, {{"iilocal.skill_fork", outcome.execution}}};
        }
        return ToolResult{"Loaded skill " + message.metadata["iilocal.skill"].object()["name"].text() + ". Follow the injected skill instructions on the next turn.",
            {{"success", true}, {"status", "inline"}, {"commandName", message.metadata["iilocal.skill"].object()["name"]}}, false, {},
            {{"iilocal.skill_result", ii::json::Object{{"version", 1}, {"message", toJson(message)}}}}};
        }};
    };
    return tool;
}
std::vector<Message> pendingSkillMessages(const std::vector<Message>& messages) {
    std::set<std::string> injected; std::set<std::string> calls; std::vector<Message> pending;
    for (const auto& message : messages) if (message.role == MessageRole::User)
        injected.insert(message.metadata["iilocal.skill_parent"].text());
    for (const auto& message : messages) {
        if (message.role == MessageRole::Assistant) {
            calls.clear(); for (const auto& call : message.toolCalls) if (call.name == "Skill") calls.insert(call.id);
        } else if (message.role == MessageRole::Tool && calls.erase(message.toolCallId) && !message.isError && !injected.contains(message.id)) {
            const auto result = message.metadata["iilocal.skill_result"].object(); if (result["version"] != 1) continue;
            auto prompt = messageFromJson(result["message"].object());
            require(prompt.role == MessageRole::User && prompt.toolCalls.empty() && prompt.toolCallId.empty()
                && prompt.metadata["iilocal.skill"].object()["format_version"] == 1, "Invalid persisted skill prompt", ErrorCode::ProtocolError);
            prompt.metadata["iilocal.skill_parent"] = message.id; pending.push_back(std::move(prompt));
        }
    }
    return pending;
}
}
}
