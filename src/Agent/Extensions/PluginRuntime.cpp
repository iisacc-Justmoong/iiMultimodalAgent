#include <AgentText.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <memory>
#include <iiMultimodalAgent/agent/PluginRuntime.h>
#include <iiMultimodalAgent/agent/Engine.h>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool ok,const std::string& text){if(!ok)throw Error(ErrorCode::InvalidArgument,text);}
bool inside(const std::string& p,const std::string& root){return p==root||p.starts_with(root+'/');}
}
PluginRuntime::PluginRuntime(PluginSnapshot s,CommandHookOptions options):snapshot(std::move(s)){
    workspace=iiFileProvider::fsio::PathInfo(options.workingDirectory).canonical();
    require(!workspace.empty()&&iiFileProvider::fsio::PathInfo(workspace).directory(),"Plugin runtime workspace must exist");
    const auto store=iiFileProvider::fsio::PathInfo(snapshot.storeDirectory).canonical();
    require(!store.empty()&&!inside(store,workspace)&&!inside(workspace,store),"Plugin store and tool workspace must be disjoint");
    for(const auto& hook:snapshot.hooks){
        auto config=options;config.workingDirectory=workspace;
        config.environment.insert_or_assign("CLAUDE_PLUGIN_ROOT",hook.root);config.environment.insert_or_assign("CLAUDE_PLUGIN_DATA",hook.dataDirectory);
        callbacks.push_back(CommandHooks(hook.settings,std::move(config)).callback());
    }
}
void PluginRuntime::attach(EngineOptions& engine,AgentProfileOptions& profiles,McpConnectionOptions& mcp,std::shared_ptr<PluginRuntime> runtime){
    require(bool(runtime)&&!engine.pluginSnapshot,"Plugins must be attached once before constructing the engines");
    require(iiFileProvider::fsio::PathInfo(mcp.workingDirectory).canonical()==runtime->workspace,"Plugin MCP and engine workspace must agree");
    auto e=engine;auto p=profiles;auto m=mcp;
    e.skills.sources.append_range(runtime->snapshot.skills);p.pluginSources.append_range(runtime->snapshot.agents);
    e.hooks.append_range(runtime->callbacks);e.lsp.servers.append_range(runtime->snapshot.lsp.servers);
    e.lsp.protectedPaths.push_back(runtime->snapshot.storeDirectory);
    // Validate limits, schemas, collisions and content before changing any caller options.
    (void)discoverSkills(runtime->workspace,e.skills);
    const auto agents=discoverAgentProfiles(runtime->workspace,p);
    for(const auto& failed:agents.failedFiles)
        require(failed.object()["source"]!="plugin","A plugin agent profile failed validation during activation");
    Lsp validate(e.lsp);
    for(auto it=runtime->snapshot.mcpServers.begin();it!=runtime->snapshot.mcpServers.end();++it){
        require(!m.inlineServers.contains(it->first),"Plugin MCP server conflicts with a host definition");
        m.inlineServers[it->first]=it->second;
        require(!m.serverVariables.contains(it->first),"Plugin MCP variables conflict with host variables");
        m.serverVariables[it->first]=agent_text::lookup(runtime->snapshot.mcpVariables,it->first);
        m.normalizedNameServers.insert(it->first);
    }
    require(m.inlineServers.size()<=m.maxServers,"Plugin MCP server count exceeds the host limit");
    e.pluginSnapshot=std::make_shared<const PluginSnapshot>(runtime->snapshot);
    engine=std::move(e);profiles=std::move(p);mcp=std::move(m);
}
ii::json::Object PluginRuntime::status() const{return snapshot.toJson();}
}
