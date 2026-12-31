#include <unicode/uidna.h>
#include <iiSDKCore/Core/Text/Uri.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <vector>
#include <map>
#include <set>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/PermissionRulesInternal.h>
#include <tree_sitter/api.h>
#include <algorithm>
#include <chrono>
#include <memory>
extern "C" {
#include "wildmatch.h"
}

extern "C" const TSLanguage* tree_sitter_bash();
namespace iiMultimodalAgent::agent {
namespace {
void require(bool ok, const std::string& message) { if (!ok) throw Error(ErrorCode::InvalidArgument, message); }
struct Rule { std::string tool, content; bool whole = true; std::string root, home; bool settings = false; };
Rule parse(const std::string& value) {
    Rule r; bool escaped = false; int start = -1, end = -1;
    for (int i = 0; i < value.size(); ++i) {
        const auto c = value[i];
        if (escaped) { escaped = false; continue; }
        if (c == '\\') { escaped = true; continue; }
        if (c == '(') { require(start < 0, "Nested permission rule parentheses must be escaped"); start = i; }
        if (c == ')') { require(start >= 0 && end < 0, "Unmatched permission rule parenthesis"); end = i; }
    }
    require(!escaped && (start < 0 || end == value.size() - 1), "Unclosed permission rule or trailing content");
    r.tool = start < 0 ? value : value.substr(0,start);
    static const agent_text::Pattern valid("\\A[A-Za-z0-9_.:*?-]{1,256}\\z");
    require(valid.search(r.tool).matched(), "Invalid permission tool pattern");
    if (start >= 0) {
        r.content = value.substr(start + 1, end - start - 1);
        agent_text::substitute(agent_text::substitute(agent_text::substitute(r.content,"\\(", "("),"\\)", ")"),"\\\\", "\\");
        r.whole = r.content.empty() || r.content == "*";
    }
    return r;
}
bool glob(const std::string& pattern, const std::string& value) {
    return agent_text::Pattern(agent_text::wildcard(pattern,
        true)).search(value).matched();
}
bool toolMatch(const std::string& pattern, const std::string& name) {
    return glob(pattern, name) || (pattern.starts_with("mcp__") && !pattern.substr(5).contains("__") && name.starts_with(pattern + "__"));
}
bool inside(const std::string& path, const std::string& root) { return !root.empty() && (path == root || path.starts_with(root.ends_with('/')?root:root + '/')); }
bool inWorkingDirectories(const std::string& path,const ToolContext& context) {
    if(path.empty())return false;
    if(inside(path,iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical()))return true;
    return std::any_of(context.workingDirectories.cbegin(),context.workingDirectories.cend(),[&](const auto& root){return inside(path,root);});
}
std::string canonicalTarget(std::string path) {
    std::vector<std::string> suffix;
    while (!iiFileProvider::fsio::PathInfo(path).exists()) {
        const iiFileProvider::fsio::PathInfo info(path);
        if (info.linked() || iiFileProvider::fsio::PathInfo(path).root()) return {};
        suffix.insert(suffix.begin(), info.name()); const auto parent = info.parent(); if (parent == path) return {}; path = parent;
    }
    const auto resolved = iiFileProvider::fsio::PathInfo(path).canonical();
    // A trailing separator would make the last regular file look like a
    // parent directory to a directory-only permission pattern.
    if(resolved.empty()||suffix.empty())return resolved;
    return iiFileProvider::fsio::text((iiFileProvider::fsio::path(resolved)/iiFileProvider::fsio::path(ii::core::join_fields(suffix, '/'))).lexically_normal());
}
bool pathGlob(const std::string& pattern, const std::string& path) {
    std::string expression = "\\A";
    for (std::ptrdiff_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == '*') {
            if (i + 1 < pattern.size() && pattern[i + 1] == '*') {
                ++i;
                if (i + 1 < pattern.size() && pattern[i + 1] == '/') { ++i; expression += "(?:.*/)?"; }
                else expression += ".*";
            } else expression += "[^/]*";
        } else if (pattern[i] == '?') expression += "[^/]";
        else expression += agent_text::literal(pattern.substr(i, 1));
    }
    return agent_text::Pattern(expression + "\\z").search(path).matched();
}
bool fileMatch(const std::string& content, const std::string& path, const ToolContext& context, bool allow) {
    if (path.empty() || context.workingDirectory.empty()) return false;
    const auto root = iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical();
    const auto lexical = iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::path(path).is_absolute() ? path : iiFileProvider::fsio::PathInfo(root).join(path)).lexically_normal());
    const auto canonical = canonicalTarget(lexical);
    auto pattern = iiFileProvider::fsio::path(content).is_absolute() ? content : iiFileProvider::fsio::PathInfo(root).join(content);
    pattern = iiFileProvider::fsio::text(iiFileProvider::fsio::path(pattern).lexically_normal());
    if (allow) return inWorkingDirectories(lexical, context) && inWorkingDirectories(canonical, context) && pathGlob(pattern, lexical) && pathGlob(pattern, canonical);
    return pathGlob(pattern, lexical) || (!canonical.empty() && pathGlob(pattern, canonical));
}
bool named(const Rule& rule, const std::string& name) {
    return toolMatch(rule.tool,name) || (rule.settings && rule.tool=="Edit" && (name=="Write"||name=="NotebookEdit"));
}
struct FilePattern { std::string pattern; bool negative=false, anchored=false, directory=false; };
// wildmatch is byte based. Map the sorted non-ASCII UTF-16 units to a private
// alphabet, preserving character ranges and one-unit '?' matching. Lowercase
// both inputs before mapping; no filesystem or locale-dependent folding.
/// A permission bound to one host must never authorize a lookalike or an
/// invalid IDN. Compare complete ASCII DNS names after UTS 46 validation.
std::string dnsName(std::string_view host){
    if(host.empty()||host.size()>4096)return {};
    UErrorCode status=U_ZERO_ERROR;
    std::unique_ptr<UIDNA,decltype(&uidna_close)> processor(
        uidna_openUTS46(UIDNA_USE_STD3_RULES|UIDNA_CHECK_BIDI|UIDNA_CHECK_CONTEXTJ|UIDNA_NONTRANSITIONAL_TO_ASCII,&status),uidna_close);
    if(!processor||U_FAILURE(status))return {};
    UIDNAInfo info=UIDNA_INFO_INITIALIZER;
    char result[256];
    auto count=uidna_nameToASCII_UTF8(processor.get(),host.data(),int(host.size()),result,sizeof(result),&info,&status);
    if(U_FAILURE(status)||info.errors||count<=0||count>255)return {};
    return ii::core::ascii_lower(std::string_view(result,count));
}
std::pair<std::string,std::string> patternBytes(std::string pattern, std::string value) {
    require(!pattern.contains('\0')&&!value.contains('\0'),"Permission pattern input contains NUL");
    if (pattern.size() > 4096 || value.size() > 16384)
        throw Error(ErrorCode::ResourceLimit,"Permission pattern input exceeds limit");
    // node-ignore uses JavaScript character classes: leading ! is literal,
    // whereas wildmatch treats it as class negation. ^ remains negation.
    std::string translated;
    for(std::ptrdiff_t i=0;i<pattern.size();++i) {
        translated+=pattern[i];
        if(pattern[i]=='\\'&&i+1<pattern.size())translated+=pattern[++i];
        else if(pattern[i]=='['&&i+1<pattern.size()&&pattern[i+1]=='!') { translated+="\\!";++i; }
    }
    const auto lowerPattern=agent_text::fold(translated),lowerValue=agent_text::fold(value);
    auto utf16=[](std::string_view text){
        std::u16string result;
        for(auto scalar:agent_text::points(text)){
            if(scalar<0x10000)result+=char16_t(scalar);
            else{scalar-=0x10000;result+=char16_t(0xd800+(scalar>>10));result+=char16_t(0xdc00+(scalar&1023));}
        }
        return result;
    };
    auto a=utf16(lowerPattern),b=utf16(lowerValue);
    std::vector<char16_t> units;
    for(auto* text:{&a,&b})for(char16_t unit:*text)
        if(unit>127&&!std::ranges::contains(units,unit)){
            if(units.size()==128)throw Error(ErrorCode::ResourceLimit,"Permission pattern alphabet exceeds limit");
            units.push_back(unit);
        }
    std::ranges::sort(units);
    auto encode=[&](const std::u16string& text) {
        std::string bytes;bytes.reserve(text.size());
        for(auto c:text)bytes.push_back(c<128?char(c):char(128+(std::lower_bound(units.begin(),units.end(),c)-units.begin())));
        return bytes;
    };
    return {encode(a),encode(b)};
}
bool settingsPathMatch(const std::vector<Rule>& rules, const std::string& name, const std::string& path, const ToolContext& context) {
    context.cancellation.throwIfCancelled();
    std::map<std::string,std::vector<FilePattern>> groups;
    for(const auto& rule:rules) {
        if(!rule.settings || !named(rule,name) || rule.whole) continue;
        std::string pattern=rule.content;FilePattern item;
        require(!pattern.contains('\n')&&!pattern.contains('\r'),"Permission file patterns must contain one line");
        item.negative=pattern.starts_with('!');if(item.negative)pattern.erase(0,1);
        if(pattern.starts_with('#')||pattern.empty())continue;
        while(pattern.ends_with(' ')&&!pattern.ends_with("\\ "))pattern.erase(pattern.size()-(1));
        std::string root=context.workingDirectory;
        if(!item.negative&&pattern.starts_with("//")){
#ifdef _WIN32
            root=iiFileProvider::fsio::PathInfo(path).absolute().substr(0,3);
#else
            root="/";
#endif
            pattern.erase(0,2);item.anchored=true;
        }
        else if(!item.negative&&pattern.starts_with("~/")){require(!rule.home.empty(),"Permission home directory must be supplied by the host");root=rule.home;pattern.erase(0,2);item.anchored=true;}
        #ifdef _WIN32
        else if(pattern.size()>3 && pattern[0]=='/' && pattern[2]==':' && pattern[3]=='/') {
            root=pattern.substr(1,3);pattern.erase(0,4);item.anchored=true;
        }
#endif
        else if(pattern.starts_with('/')){if(!item.negative)root=rule.root;pattern.erase(0,1);item.anchored=true;}
        if(pattern.starts_with("./"))pattern.erase(0,2);
        if(pattern.ends_with("/**"))pattern.erase(pattern.size()-(3));
        item.directory=pattern.ends_with('/');if(item.directory)pattern.erase(pattern.size()-(1));
        item.anchored|=pattern.contains('/');item.pattern=pattern;
        require(!root.empty()&&iiFileProvider::fsio::path(root).is_absolute(),"Permission setting rule root must be absolute");
        auto& group=groups[iiFileProvider::fsio::text(iiFileProvider::fsio::path(root).lexically_normal())];
        if(std::none_of(group.begin(),group.end(),[&](const auto& old) {
            return old.pattern==item.pattern&&old.negative==item.negative&&old.anchored==item.anchored&&old.directory==item.directory;
        })) group.push_back(item);
    }
    // Filesystem latency and rule preparation are not wildcard matching work.
    const bool pathIsDirectory=!groups.empty()&&iiFileProvider::fsio::PathInfo(path).directory();
    context.cancellation.throwIfCancelled();
    struct Budget { const CancellationToken& token; std::chrono::steady_clock::time_point deadline; };
    Budget budget{context.cancellation,std::chrono::steady_clock::now()+std::chrono::milliseconds(100)};
    iilocal_wildmatch_limits limits{500000,0,[](void* payload) {
        const auto& value=*static_cast<Budget*>(payload);
        return int(value.token.isCancelled()||std::chrono::steady_clock::now()>=value.deadline);
    },&budget};
    for(auto group=groups.begin();group!=groups.end();++group) {
        const auto relative=iiFileProvider::fsio::PathInfo(group->first).relative(path);
        if(relative=="."||relative==".."||relative.starts_with("../")||iiFileProvider::fsio::path(relative).is_absolute())continue;
        const auto parts=ii::core::split_fields(relative, '/');std::string current;
        for(std::ptrdiff_t n=0;n<parts.size();++n) {
            context.cancellation.throwIfCancelled();current+=(current.empty()?std::string():std::string("/"))+parts[n];
            const bool directory=n+1<parts.size()||pathIsDirectory;bool ignored=false;
            for(const auto& pattern:group->second) {
                if(pattern.directory&&!directory)continue;
                const auto bytes=patternBytes(pattern.pattern,pattern.anchored?current:parts[n]);
                const auto match=iilocal_wildmatch(bytes.first.data(),bytes.second.data(),WM_PATHNAME,&limits);
                context.cancellation.throwIfCancelled();
                if(match==WM_ABORT_LIMIT) throw Error(ErrorCode::ResourceLimit,"Permission pattern work limit exceeded");
                if(match==WM_MATCH)ignored=!pattern.negative;
            }
            if(ignored)return true;
        }
    }
    return false;
}
bool fileRulesMatch(const std::vector<Rule>& rules,const std::string& name,const std::string& path,const ToolContext& context,bool allow) {
    for(const auto& rule:rules)if(named(rule,name)&&(rule.whole||(!rule.settings&&fileMatch(rule.content,path,context,allow))))return true;
    if(path.empty()||context.workingDirectory.empty())return false;
    const auto root=iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical();
    const auto lexical=iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::path(path).is_absolute()?path:iiFileProvider::fsio::PathInfo(root).join(path)).lexically_normal());
    const auto canonical=canonicalTarget(lexical);
    if(allow)return inWorkingDirectories(lexical,context)&&inWorkingDirectories(canonical,context)&&settingsPathMatch(rules,name,lexical,context)&&settingsPathMatch(rules,name,canonical,context);
    return settingsPathMatch(rules,name,lexical,context)||(!canonical.empty()&&settingsPathMatch(rules,name,canonical,context));
}
bool valueMatch(const Rule& rule, const std::string& name, const ii::json::Object& args, const ToolContext& context, bool allow) {
    if (!toolMatch(rule.tool, name)) return false;
    if (rule.whole) return true;
    if (name == "Read" || name == "Write" || name == "Edit") return fileMatch(rule.content, args["path"].text(), context, allow);
    if (name == "Skill" || name == "Agent") {
        auto value = args[name == "Skill" ? "skill" : "subagent_type"].text();
        if (name == "Skill" && value.starts_with('/')) value.erase(0, 1);
        return rule.content.ends_with(":*") ? value.starts_with(rule.content.substr(0,rule.content.size()-(2))) : value == rule.content;
    }
    if(name=="WebFetch"&&rule.content.starts_with("domain:")) {
        const auto url=ii::core::parse_uri(args["url"].text());
        if(!url)return false;
        const auto host=dnsName(url->host);
        return !host.empty()&&host==dnsName(rule.content.substr(7));
    }
    return false; // Unknown tools never treat argument rules as whole-tool grants.
}
std::string unquote(const std::string& text, bool& literal) {
    std::string result; char quote; bool escape = false;
    for (const auto c : text) {
        if (escape) {
            if (c != '\n') {
                if (quote == '"' && c != '$' && c != '`' && c != '"' && c != '\\') result += '\\';
                result += c;
            }
            escape = false;
        } else if (c == '\\' && quote != '\'') escape = true;
        else if (quote!=0) {
            if (c == quote) quote = {};
            else { if (quote == '"' && (c == '$' || c == '`')) literal = false; result += c; }
        } else if (c == '\'' || c == '"') quote = c;
        else {
            if (std::string("$`*?[]{}~").contains(c)) literal = false;
            result += c;
        }
    }
    literal &= !escape && quote==0; return result;
}
struct Command { std::string raw, normalized; std::vector<std::string> words; bool literal = true, assigned = false; };
struct Redirect { std::string path; bool write; };
struct Shell {
    std::vector<Command> commands; std::vector<Redirect> redirects;
    bool safe = true, opaque = false, unknownRedirect = false, changesDirectory = false;
};
struct ParseInput {
    std::string bytes; const CancellationToken& token;
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
};
Shell inspectShell(const std::string& text, const ToolContext& context) {
    Shell result; context.cancellation.throwIfCancelled();
    ParseInput input{text, context.cancellation};
    if (input.bytes.size() > 65536 || input.bytes.contains('\0')) { result.safe = false; result.opaque = true; return result; }
    std::unique_ptr<TSParser, decltype(&ts_parser_delete)> parser(ts_parser_new(), ts_parser_delete);
    require(parser && ts_parser_set_language(parser.get(), tree_sitter_bash()), "Cannot initialize Bash permission parser");
    TSInput source{&input, [](void* data, uint32_t offset, TSPoint, uint32_t* count) -> const char* {
        auto& value = *static_cast<ParseInput*>(data); *count = uint32_t(value.bytes.size()) - std::min(offset, uint32_t(value.bytes.size()));
        return value.bytes.data() + std::min(offset, uint32_t(value.bytes.size()));
    }, TSInputEncodingUTF8, nullptr};
    TSParseOptions options{&input, [](TSParseState* state) {
        auto& value = *static_cast<ParseInput*>(state->payload);
        return value.token.isCancelled() || std::chrono::steady_clock::now() >= value.deadline;
    }};
    std::unique_ptr<TSTree, decltype(&ts_tree_delete)> tree(ts_parser_parse_with_options(parser.get(), nullptr, source, options), ts_tree_delete);
    context.cancellation.throwIfCancelled();
    if (!tree) { result.safe = false; result.opaque = true; return result; }
    const auto root = ts_tree_root_node(tree.get());
    if (ts_node_has_error(root)) { result.safe = false; result.opaque = true; }
    auto raw = [&](TSNode node) { return std::string(input.bytes.substr(ts_node_start_byte(node), ts_node_end_byte(node) - ts_node_start_byte(node))); };
    std::vector<TSNode> stack{root}; int visited = 0;
    while (!stack.empty()) {
        context.cancellation.throwIfCancelled();
        if (++visited > 8192 || std::chrono::steady_clock::now() >= input.deadline) { result.safe = false; result.opaque = true; break; }
        const auto node=stack.back();stack.pop_back();const std::string type=ts_node_type(node);
        if (type == "command") {
            Command command; command.raw = raw(node);
            for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
                const auto child = ts_node_named_child(node, i); const std::string kind = ts_node_type(child);
                if (kind == "variable_assignment") { command.assigned = true; continue; }
                if (kind == "file_redirect") continue;
                if (kind == "command_name" || kind == "word" || kind == "raw_string" || kind == "string" || kind == "number" || kind == "concatenation") {
                    bool literal = true; const auto value = unquote(raw(child), literal); command.words.push_back(value); command.literal &= literal;
                    if (kind == "command_name" && !literal) result.opaque = true;
                } else { command.literal = false; command.words.push_back(raw(child)); }
            }
            command.normalized = ii::core::join_fields(command.words, ' ');
            if (command.words.empty()) result.opaque = true;
            const auto name=command.words.empty()?std::string{}:command.words.front();
            // Joining normalized words must not turn one executable named
            // "git status" into the executable/argument pair git + status.
            if (std::any_of(name.cbegin(), name.cend(), [](char c) { return agent_text::space(c); })) result.safe = false;
            if (std::set<std::string>{"cd", "pushd", "popd"}.contains(name)) result.changesDirectory = true;
            if (std::set<std::string>{"eval", "source", ".", "bash", "sh", "zsh", "dash", "ksh", "exec", "env", "command", "builtin", "sudo", "xargs", "timeout", "nice", "nohup"}.contains(name)) {
                result.safe = false;
                // Treat wrappers/interpreters as opaque for argument deny/ask rules.
                // Host whole-tool or exact-command permission remains explicit authority.
                result.opaque = true;
            }
            result.safe &= command.literal && !command.assigned; result.commands.push_back(std::move(command));
        } else if (type == "file_redirect") {
            TSNode target{}; std::string op;
            if (ts_node_has_error(node)) { result.safe = false; result.unknownRedirect = true; }
            for (uint32_t i = 0; i < ts_node_child_count(node); ++i) {
                const auto child = ts_node_child(node, i);
                if (!ts_node_is_named(child)) op = raw(child);
                else if (std::string(ts_node_type(child)) != "file_descriptor") {
                    // This grammar can group trailing command arguments with the
                    // redirect destination. Do not silently choose the last one.
                    if (!ts_node_is_null(target)) { result.safe = false; result.unknownRedirect = true; }
                    target = child;
                }
            }
            bool literal = true; const auto path = ts_node_is_null(target) ? std::string() : unquote(raw(target), literal);
            static const agent_text::Pattern descriptorPattern("\\A[012-]\\z");
            if ((op == ">&" || op == "<&") && descriptorPattern.search(path).matched()) continue;
            if (!literal || path.empty() || !std::set<std::string>{">", ">>", ">|", "&>", "&>>", "<"}.contains(op)) {
                result.safe = false; result.unknownRedirect = true;
            } else result.redirects.push_back({path, op != "<"});
        } else if (type == "command_substitution" || type == "process_substitution" || type == "simple_expansion" || type == "expansion"
                   || type == "arithmetic_expansion" || type == "heredoc_redirect" || type == "herestring_redirect") result.safe = false;
        else if (ts_node_is_named(node) && !std::set<std::string>{"program", "list", "pipeline", "subshell", "redirected_statement", "command_name", "word", "raw_string", "string", "string_content", "number", "concatenation", "comment", "file_descriptor"}.contains(type)) {
            result.safe = false;
            if (type != "variable_assignment" && type != "variable_name") result.opaque = true;
        } else if (!ts_node_is_named(node) && type == "&") result.safe = false;
        for (uint32_t i = ts_node_child_count(node); i > 0; --i) stack.push_back(ts_node_child(node, i - 1));
    }
    if (result.commands.empty()) result.safe = false;
    if (result.changesDirectory) result.safe = false;
    for (const auto& redirect : result.redirects) {
        const auto rootPath = iiFileProvider::fsio::PathInfo(context.workingDirectory).canonical();
        const auto path = iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::path(redirect.path).is_absolute() ? redirect.path : iiFileProvider::fsio::PathInfo(rootPath).join(redirect.path)).lexically_normal());
        if (context.workingDirectory.empty() || !inWorkingDirectories(path, context) || !inWorkingDirectories(canonicalTarget(path), context)) result.safe = false;
    }
    return result;
}
bool commandMatch(const std::string& pattern, const std::string& value) {
    if (pattern.ends_with(":*")) { const auto prefix = pattern.substr(0,pattern.size()-(2)); return value == prefix || value.starts_with(prefix + ' '); }
    auto expression = agent_text::literal(pattern);
    agent_text::substitute(agent_text::substitute(expression,"\\*", ".*"),"\\?", ".");
    return agent_text::Pattern("\\A" + expression + "\\z", agent_text::dot_all).search(value).matched();
}
}
bool detail::readOnlyShell(const ii::json::Object& args,const ToolContext& context) {
#if !(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)
    (void)(args);(void)(context);return false;
#else
    if(args["run_in_background"].flag())return false;
    const auto shell=inspectShell(args["command"].text(),context);
    if(!shell.safe||shell.opaque||shell.unknownRedirect||shell.changesDirectory)return false;
    auto pathAllowed=[&](const std::string& value,bool directoryAllowed=false) {
        if(value.empty()||value=="-")return false;
        const auto lexical=iiFileProvider::fsio::text(iiFileProvider::fsio::path(iiFileProvider::fsio::path(value).is_absolute()?value:iiFileProvider::fsio::PathInfo(context.workingDirectory).join(value)).lexically_normal());
        const iiFileProvider::fsio::PathInfo info(lexical);const auto canonical=info.canonical();
        if(!info.exists()||info.linked()||(!info.regular()&&!(directoryAllowed&&info.directory()))
            ||!inWorkingDirectories(lexical,context)||!inWorkingDirectories(canonical,context))return false;
        auto denied=context.protectedPaths;if(!context.plansDirectory.empty())denied.push_back(context.plansDirectory);
        for(const auto& path:denied)for(const auto& root:{iiFileProvider::fsio::text(iiFileProvider::fsio::path(path).lexically_normal()),iiFileProvider::fsio::PathInfo(path).canonical()})
            if(!root.empty()&&(inside(lexical,root)||inside(canonical,root)||(info.directory()&&(inside(root,lexical)||inside(root,canonical)))))return false;
        return true;
    };
    for(const auto& redirect:shell.redirects)if(redirect.write||!pathAllowed(redirect.path))return false;
    for(const auto& command:shell.commands) {
        auto words=command.words;if(words.empty())return false;auto executable=words.front();words.erase(words.begin());auto name=executable;
        if(executable.contains('/')) {
            name=iiFileProvider::fsio::PathInfo(executable).name();
            if(executable!="/bin/"+name&&executable!="/usr/bin/"+name)return false;
        }
        if(std::set<std::string>{"true","false"}.contains(name)){if(!words.empty())return false;continue;}
        if(name=="pwd"){if(!words.empty()&&words!=std::vector<std::string>{"-P"}&&words!=std::vector<std::string>{"-L"})return false;continue;}
        if(name=="echo")continue;
        if(name=="printf") {
            // Bash printf can assign variables through -v and %n, including PATH.
            auto literal=words;if(!literal.empty()&&literal.front()=="--")literal.erase(literal.begin());
            if(literal.empty()||literal.front().starts_with('-'))return false;
            const auto format=literal.front();
            for(std::ptrdiff_t i=0;i<format.size();++i)if(format[i]=='%') {
                if(i+1<format.size()&&format[i+1]=='%'){++i;continue;}
                static const agent_text::Pattern formatPattern("\\A%[-+ #0]*[0-9]*(?:\\.[0-9]+)?[diouxXeEfFgGaAcsbq]");
                const auto match=formatPattern.search(format.substr(i));
                if(!match.matched())return false;i+=match.length()-1;
            }
            continue;
        }
        static const std::map<std::string,std::string> flags{{"cat","benstuvET"},{"wc","clmwL"},{"head",""},{"tail",""},{"ls","1aAbBcCdFgGhHiklmnopqQrRsStuUwx"}};
        if(!flags.contains(name))return false;
        bool options=true;int paths=0;
        for(std::ptrdiff_t i=0;i<words.size();++i) {
            const auto word=words[i];if(options&&word=="--"){options=false;continue;}
            if(options&&word.starts_with('-')) {
                if((name=="head"||name=="tail")&&(word=="-n"||word=="-c")) {
                    static const agent_text::Pattern countPattern("\\A[0-9]{1,7}\\z");
                    if(++i>=words.size()||!countPattern.search(words[i]).matched())return false;continue;
                }
                static const agent_text::Pattern countOptionPattern("\\A-[nc]?[0-9]{1,7}\\z");
                if((name=="head"||name=="tail")&&countOptionPattern.search(word).matched())continue;
                if(word.size()<2||word.starts_with("--"))return false;
                for(const auto flag:word.substr(1))if(!flags.at(name).contains(flag))return false;
                // Recursive listing and symlink-following flags would require a separate tree scope check.
                if(name=="ls"&&(word.contains('R')||word.contains('H')))return false;
            }else{++paths;if(!pathAllowed(word,name=="ls"))return false;}
        }
        if(name=="ls"&&paths==0&&!pathAllowed(".",true))return false;
        // A pathless filter reads only pipe/stdin, which the host closes at EOF.
    }
    return true;
#endif
}
std::vector<std::string> parsePermissionRules(const std::vector<std::string>& input) {
    std::vector<std::string> result; std::ptrdiff_t bytes = 0;
    for (const auto& value : input) {
        bytes += value.size(); require(bytes <= 65536 && !value.contains('\0'), "Permission rule list exceeds limits");
        std::string part; bool escaped = false; int depth = 0;
        auto append = [&] { if (!part.empty()) { require(part.size() <= 4096 && result.size() < 256, "Permission rule limit exceeded"); parse(part); result.push_back(part); part.clear(); } };
        for (const auto c : value) {
            if (escaped) { part += c; escaped = false; continue; }
            if (c == '\\') { part += c; escaped = true; continue; }
            if (c == '(') { ++depth; require(depth == 1, "Nested permission parentheses must be escaped"); }
            if (c == ')') { --depth; require(depth == 0, "Unmatched permission rule parenthesis"); }
            if (!depth && (agent_text::space(c) || c == ',')) append(); else part += c;
        }
        require(!escaped && !depth, "Unclosed permission rule"); append();
    }
    agent_text::unique(result); return result;
}
namespace detail {
bool permissionRulesMatch(const std::vector<PermissionRule>& input, const ToolDefinition& tool, const ii::json::Object& args, const ToolContext& context, bool allow) {
    std::vector<std::string> strings;for(const auto& item:input)strings.push_back(item.toolPattern);parsePermissionRules(strings);
    std::vector<Rule> rules; for (const auto& item : input) { auto rule=parse(item.toolPattern);rule.root=item.rootDirectory;rule.home=item.homeDirectory;rule.settings=item.settingsSyntax;rules.push_back(rule); }
    if(tool.name=="Read"||tool.name=="Write"||tool.name=="Edit")return fileRulesMatch(rules,tool.name,args["path"].text(),context,allow);
    if(tool.name=="NotebookEdit")return fileRulesMatch(rules,tool.name,args["notebook_path"].text(),context,allow);
    if(tool.name=="LSP")return fileRulesMatch(rules,"LSP",args["filePath"].text(),context,allow)
        ||(!allow&&fileRulesMatch(rules,"Read",args["filePath"].text(),context,false));
    if (tool.name != "Bash") return std::any_of(rules.begin(), rules.end(), [&](const auto& r) { return valueMatch(r, tool.name, args, context, allow); });
    std::vector<Rule> bash, files;
    for (const auto& r : rules) {
        if (toolMatch(r.tool, tool.name)) {
            if (r.whole) return true;
            bash.push_back(r);
        }
        if (!allow && (named(r, "Read") || named(r, "Write"))) files.push_back(r);
    }
    if (bash.empty() && files.empty()) return false;
#if !(defined(__unix__) || defined(__APPLE__)) && !defined(_WIN32)
    // Unsupported executors cannot prove Bash command semantics.
    return !allow;
#else
    const auto command = ii::core::trim_ascii(args["command"].text()); const auto shell = inspectShell(command, context);
    if (!allow && (!bash.empty() && shell.opaque)) return true; // Cannot exclude a denied/ask operation.
    if (!allow && !files.empty() && (shell.unknownRedirect || (shell.changesDirectory && !shell.redirects.empty()))) return true;
    for (const auto& redirect : shell.redirects)
        if (fileRulesMatch(files, redirect.write ? "Write" : "Read", redirect.path, context, false)) return true;
    for (const auto& r : bash) if (!r.content.contains('*') && !r.content.contains('?') && command == r.content) return true;
    auto covered = [&](const Command& cmd) {
        return std::any_of(bash.begin(), bash.end(), [&](const auto& r) {
            // The AST isolates leaves. Never run prefix/wildcard matching on a compound string.
            return commandMatch(r.content, cmd.raw) || commandMatch(r.content, cmd.normalized);
        });
    };
    if (allow) return shell.safe && std::all_of(shell.commands.begin(), shell.commands.end(), covered);
    return std::any_of(shell.commands.begin(), shell.commands.end(), covered);
#endif
}
}
}
