#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <vector>
#include <map>
#include <set>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/ToolSearch.h>
#include <algorithm>

namespace iiMultimodalAgent::agent {
namespace {
std::string fingerprint(const ToolDefinition& tool) {
    auto value = toJson(tool);
    value["deferred"] = tool.deferred; value["editsFiles"] = tool.editsFiles;
    return std::string(iiFileProvider::native::sha256(ii::json::serialize(value)));
}
std::string words(std::string value) {
    value=agent_text::Pattern("([a-z])([A-Z])").replace(value,"\\1 \\2");
    return agent_text::fold(value);
}
}
ToolResult searchTools(const std::vector<ToolDefinition>& definitions, const std::string& input, int limit) {
    const auto query = ii::core::trim_ascii(input);
    if (query.empty() || query.size() > 4096 || limit < 1 || limit > 100)
        throw Error(ErrorCode::InvalidArgument, "ToolSearch requires a nonempty query of at most 4096 characters and 1..100 results");
    std::vector<ToolDefinition> selected; std::vector<std::string> missing; std::set<std::string> seen;
    const auto lower = agent_text::fold(query);
    auto select = [&](const std::string& name) {
        const auto it = std::find_if(definitions.begin(), definitions.end(), [&](const auto& d) {
            return ii::core::ascii_lower(d.name).compare(ii::core::ascii_lower(name)) == 0;
        });
        if (it == definitions.end()) return false;
        if (!seen.contains(it->name) && selected.size() < limit) { selected.push_back(*it); seen.insert(it->name); }
        return true;
    };
    if (lower.starts_with("select:")) {
        const auto names = ii::core::split_fields(query.substr(7), ',', true);
        if (names.empty()) throw Error(ErrorCode::InvalidArgument, "ToolSearch select requires a tool name");
        for (const auto& name : names) if (!select(ii::core::trim_ascii(name))) missing.push_back(ii::core::trim_ascii(name));
    } else if (!select(query)) {
        if (lower.starts_with("mcp__") && lower.size() > 5) {
            for (const auto& d : definitions)
                if (d.deferred && agent_text::fold(d.name).starts_with(lower)) select(d.name);
        }
        if (selected.empty()) {
            const auto terms = agent_text::Pattern("\\s+").tokens(lower);
            std::vector<std::pair<int, ToolDefinition>> scored;
            for (const auto& d : definitions) {
                if (!d.deferred) continue;
                const auto name = words(d.name);
                const auto parts = agent_text::Pattern("[^\\p{L}\\p{N}]+").tokens(name);
                const auto description = words(d.description);
                const auto hints = words(d.metadata["app_id"].text() + ' ' + d.metadata["server_name"].text()
                    + ' ' + d.metadata["search_hint"].text());
                int score = 0; bool eligible = true;
                for (auto term : terms) {
                    const bool required = term.starts_with('+') && term.size() > 1;
                    if (required) term.erase(0, 1);
                    const bool inName = name.contains(term), inDescription = description.contains(term), inHints = hints.contains(term);
                    if (required && !inName && !inDescription && !inHints) { eligible = false; break; }
                    if (std::ranges::contains(parts, term)) score += 16;
                    else if (inName) score += 8;
                    if (inHints) score += 4;
                    if (inDescription) score += 2;
                }
                if (eligible && score) scored.push_back({score, d});
            }
            std::sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) {
                return a.first != b.first ? a.first > b.first : a.second.name < b.second.name;
            });
            for (const auto& item : scored) { if (selected.size() >= limit) break; select(item.second.name); }
        }
    }
    ii::json::Array matches, tools, entries;
    for (const auto& d : selected) {
        matches.push_back(d.name); tools.push_back(toJson(d));
        if (d.deferred) entries.push_back(ii::json::Object{{"name", d.name}, {"fingerprint", fingerprint(d)}});
    }
    const auto total = std::count_if(definitions.begin(), definitions.end(), [](const auto& d) { return d.deferred; });
    ToolResult result;
    result.data = {{"query", query}, {"matches", matches}, {"tools", tools}, {"missing", ii::json::string_array(missing)},
        {"total_deferred_tools", int(total)}};
    result.metadata = {{"iilocal.tool_search", ii::json::Object{{"version", 1}, {"entries", entries}}}};
    const auto bytes = ii::json::serialize(result.data);
    if (bytes.size() > 4 * 1024 * 1024) throw Error(ErrorCode::ResourceLimit, "ToolSearch result is too large; select fewer tools");
    // Full schemas travel in data and in the next ModelRequest::tools. Avoid
    // presenting duplicated metadata as an observation of the user's task.
    std::vector<std::string> names; for (const auto& d : selected) names.push_back(d.name);
    result.text = names.empty() ? "No matching tool was found. Try different keywords or an exact tool name."
        : "Tool definitions found: " + ii::core::join_fields(names, ", ")
            + ". No operation has been executed. Call the selected tool on the next turn to perform the requested action.";
    if (!missing.empty()) result.text += " Names not found: " + ii::core::join_fields(missing, ", ") + '.';
    return result;
}
namespace detail {
void prepareToolDiscovery(ToolRegistry& registry, const Session& session, const ToolSearchOptions& options) {
    const auto catalog = registry.definitions();
    if (!options.enabled || std::none_of(catalog.begin(), catalog.end(), [](const auto& t) { return t.deferred; })) return;
    if (std::any_of(catalog.begin(), catalog.end(), [](const auto& t) { return t.name == "ToolSearch"; }))
        throw Error(ErrorCode::AlreadyExists, "ToolSearch is reserved while deferred discovery is enabled");
    std::map<std::string, std::string> fingerprints;
    for (const auto& t : catalog) if (t.deferred) fingerprints[t.name] = fingerprint(t);
    std::map<std::string, std::string> pending;
    std::vector<std::string> active;
    auto touch = [&](const std::string& name) {
        std::erase(active, name); active.push_back(name);
        while (active.size() > options.maxActiveTools) active.erase(active.begin());
    };
    for (const auto& message : session.messages) {
        if (message.role == MessageRole::Assistant) {
            pending.clear();
            for (const auto& call : message.toolCalls) pending[call.id] = call.name;
        } else if (message.role == MessageRole::Tool) {
            const auto name = agent_text::extract(pending,message.toolCallId);
            if (message.isError) continue;
            if (name == "ToolSearch") {
                const auto search = message.metadata["iilocal.tool_search"].object();
                if (search["version"] != 1) continue;
                for (const auto& entry : search["entries"].array()) {
                    const auto value = entry.object(); const auto selected = value["name"].text();
                    if (fingerprints.contains(selected) && fingerprints[selected] == value["fingerprint"].text()) touch(selected);
                }
            } else if (std::ranges::contains(active, name)) touch(name);
        }
    }
    for (const auto& t : catalog) if (t.deferred && !std::ranges::contains(active, t.name)) registry.remove(t.name);
    Tool search;
    search.definition.name = "ToolSearch";
    search.definition.description = "Find additional tools by keywords, +required terms, an MCP server prefix, or select:exact_name1,exact_name2. "
        "Returns full definitions and makes matching tools callable on the next turn. Search before calling a tool that is not currently available. "
        "Use app/server names or describe the action. Selecting a tool does not grant execution permission.";
    search.definition.readOnly = true; search.definition.concurrencySafe = true;
    search.definition.metadata = {{"source", "builtin"}};
    search.definition.inputSchema = {{"type", "object"}, {"properties", ii::json::Object{
        {"query", ii::json::Object{{"type", "string"}, {"minLength", 1}, {"maxLength", 4096}}},
        {"max_results", ii::json::Object{{"type", "integer"}, {"minimum", 1}, {"maximum", options.maxResults}}}}},
        {"required", ii::json::Array{"query"}}, {"additionalProperties", false}};
    search.execute = [catalog, options](const ii::json::Object& args, const ToolContext& context) {
        context.cancellation.throwIfCancelled();
        return searchTools(catalog, args["query"].text(), args["max_results"].int32(std::min(5, options.maxResults)));
    };
    registry.add(std::move(search));
}
}
}
