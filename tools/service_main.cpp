#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include <iiSDKCore/Core/Text/Arguments.h>
#include <iiSDKCore/Core/Text/Number.h>
#include <set>
#include <AgentText.h>
#include <PathInfo.h>
#include <thread>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <chrono>
#include <memory>
#include <iiLocalLLM.h>
#include "IpcEndpoint.h"
#include "PrivateFile.h"
#include "AgentProfileConfig.h"
#include "PermissionSettingsConfig.h"
#include "PermissionRequestsConfig.h"
#include "ProceduresConfig.h"
#include "DecisionConfig.h"
#include "MultimodalConfig.h"
#include "GraphQLConfig.h"
#include "CommandHookConfig.h"
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/McpConnections.h>
#include <iiMultimodalAgent/agent/PluginRuntime.h>
#include <iiMultimodalAgent/agent/ShellTasks.h>
#include <iiMultimodalAgent/mcp/LocalApplications.h>
#include <csignal>
#include <iostream>
#include <optional>

namespace {
volatile std::sig_atomic_t interrupted = 0;
void interrupt(int) { interrupted = 1; }
std::string required(const ii::json::Object& object, const std::string& key)
{
    const auto value = object.field(key);
    if (!value.is_text() || ii::core::trim_ascii(value.text()).empty())
        throw iiLocalLLM::Error(iiLocalLLM::ErrorCode::InvalidArgument, key + std::string(" is required"));
    return value.text();
}
}
int main(int argc, char** argv)
{
    try {
        const std::vector<ii::core::Option> optionsSpec={
            {"help","Display usage","","","h"},{"version","Display version","","","v"},
            {"socket", "Local socket path/name", "path", "", "s"},
        {"config", "JSON model catalog (optional)", "file", "", "c"},
        {"mlx-python", "Python with mlx-lm installed", "executable", "python3"},
        {"mlx-worker", "Path to mlx_worker.py", "path"},
        {"models-root", "Service-owned Models directory", "directory", "Models"},
        {"registry", "Download registry JSON (aliases, pinned manifests and URLs)", "file"},
        {"memory-budget-mib", "Model residency budget; 0 uses physical RAM policy", "MiB", "0"},
        {"memory-reserve-mib", "Live available RAM headroom", "MiB", "256"},
        {"max-models", "Maximum resident models", "count", "4"},
        {"context-tokens", "Default model context capacity", "count", "2048"},
        {"keep-alive", "Idle model lifetime, e.g. 5m or 0; default is hardware-dependent", "duration"},
        {"http-port", "Enable HTTP on 127.0.0.1; 0 selects an available port", "port"},
        {"http-workers", "Maximum ordinary HTTP responses in flight (1..64).", "count", "8"},
        {"http-control-requests", "Separate HTTP control responses in flight (1..16).", "count", "2"},
        {"agent-workspace", "Enable the agent API for this existing workspace.", "directory"},
        {"agent-state", "Private agent state directory outside the workspace.", "directory"},
        {"agent-credentials", "Private JSON object mapping client IDs to distinct random tokens (32..256 URL-safe characters).", "file"},
        {"agent-graphql-config", "Private host GraphQL endpoint configuration outside the workspace.", "file"},
        {"agent-allow", "Allow a tool permission rule, e.g. Write(src/**), Bash(git status:*) or Skill(review); repeat for more rules. Read-only tools except WebFetch are allowed by default.", "pattern"},
        {"agent-permission-settings", "Private host configuration outside the workspace for layered permission settings.", "file"},
        {"agent-permission-requests", "Private host JSON outside the workspace enabling app permission requests.", "file"},
        {"agent-procedures", "Private host JSON selecting procedure returns for app intervention.", "file"},
        {"agent-multimodal", "Private host JSON for local image/audio/speech providers.", "file"},
        {"agent-decision", "Private host JSON with quantitative success, gain, loss and cost profiles.", "file"},
        {"agent-add-dir", "Additional file working directory; repeat. Does not enable disk settings without --agent-permission-settings.", "directory"},
        {"agent-hooks", "Private command/HTTP/prompt/agent hook JSON configuration outside the workspace.", "file"},
        {"agent-mcp-config", "Host-authorized MCP configuration file; repeat in increasing priority.", "file"},
        {"agent-plugins", "Private local plugin store; applies its selected snapshot at startup.", "directory"},
        {"agent-mcp-project", "Load workspace/.mcp.json after explicit MCP configuration files."},
        {"agent-mcp-eager", "Publish all configured MCP tools to the model without ToolSearch."},
        {"agent-apps-dir", "Private registry of running local application MCP endpoints.", "directory"},
        {"agent-no-apps", "Disable discovery of running local applications."},
        {"agent-no-plan-mode", "Disable session planning and review tools."},
        {"agent-no-user-questions", "Disable AskUserQuestion."},
        {"agent-no-memory", "Disable persistent project memory context and file access."},
        {"agent-no-memory-recall", "Disable model-ranked project memory recall."},
        {"agent-no-memory-extraction", "Disable automatic project memory extraction after main-agent responses."},
        {"agent-no-session-history", "Disable owned session transcript search."},
        {"agent-no-file-checkpoints", "Disable native file checkpoints and rewind controls."},
        {"agent-no-worktrees", "Disable owned worktree lifecycle tools."},
        {"agent-worktree-config", "Private host JSON for worktree storage, base ref and sparse paths.", "file"},
        {"agent-lsp-config", "Private host JSON configuring local language servers.", "file"},
        {"agent-no-web-fetch", "Disable anonymous web page fetching and local extraction."},
        {"agent-web-model", "Local WebFetch extraction model (default: session model).", "model"},
        {"agent-web-private-origin", "Trusted exact private web origin; repeat. Still requires WebFetch domain permission.", "origin"},
        {"agent-auto-dream", "Enable automatic project memory consolidation after eligible main-agent responses."},
        {"agent-memory-recall-model", "Local selector model (default: conversation model).", "model"},
        {"agent-question-preview", "User question preview format (markdown or html).", "format", "markdown"},
        {"agent-no-tasks", "Disable persistent task and todo tools for the agent API."},
        {"agent-no-skills", "Disable local skill discovery and invocation."},
        {"agent-no-subagents", "Disable delegated local agent execution."},
        {"agent-no-teams", "Disable persistent local teammates and team messaging."},
        {"agent-no-team-task-claim", "Disable automatic shared-task assignment to local teammates."},
        {"agent-profiles", "Private JSON host configuration for profile directories, overrides and model grants.", "file"},
        {"no-agent-profiles", "Disable agent profile file discovery; retain general-purpose."},
        {"agent-subagent-options", "Private JSON file of host-owned child GenerationOptions (temperature, max_tokens, etc.).", "file"},
        {"agent-skills-dir", "Additional host-authorized skills directory; repeat in highest-priority-first order.", "directory"},
        {"agent-no-background", "Disable background shell execution and its control tools."},
        {"agent-no-auto-compact", "Disable automatic agent conversation compaction; explicit compact requests remain available."},
        {"agent-no-project-context", "Disable automatic project instruction loading for the agent API."},
        {"agent-context-exclude", "Exclude a workspace-relative instruction glob; repeat for more patterns.", "pattern"},
        {"install", "Install a local manifest bundle; repeat for multiple bundles", "directory"},
        {"hardware", "Inspect startup hardware as JSON and exit"}};
        const auto parser=ii::core::parse_arguments(std::vector<std::string>(argv+1,argv+argc),optionsSpec);
        if(parser.present("version")) {std::cout<<"iiMultimodalAgentD "<<IILOCALLLM_APP_VERSION<<'\n';return 0;}
        if(parser.present("help")){
            std::cout<<"iiMultimodalAgent local JSON IPC service\n"<<ii::core::option_help(optionsSpec);
            return parser.present("help")?0:2;
        }
        auto worker = parser.get(std::string("mlx-worker"));
        iiLocalLLM::ServiceOptions options;
        options.modelsDirectory = parser.get(std::string("models-root"));
        options.registryFile = parser.get(std::string("registry"));
        auto integer = [&](const char* key, std::uint64_t maximum) {
            bool valid = false;
            const auto value = agent_text::decimal<std::uint64_t>(parser.get(std::string_view(key)),&valid);
            if (!valid || value > maximum) throw std::runtime_error(std::string(key) + " has an invalid integer value");
            return value;
        };
        options.memoryBudgetBytes = integer("memory-budget-mib", 1048576) * 1024 * 1024;
        options.memoryReserveBytes = integer("memory-reserve-mib", 1048576) * 1024 * 1024;
        options.maxModels = int(integer("max-models", 1024));
        options.defaultContextTokens = int(integer("context-tokens", 1048576));
        iiLocalLLM::HttpOptions httpOptions;
        httpOptions.workerThreads = int(integer("http-workers", 64));
        httpOptions.maxControlRequests = int(integer("http-control-requests", 16));
        if (!httpOptions.workerThreads || !httpOptions.maxControlRequests)
            throw std::runtime_error("HTTP capacity must be positive");
        if (!parser.present("http-port") && (parser.present("http-workers") || parser.present("http-control-requests")))
            throw std::runtime_error("HTTP capacity options require --http-port");
        if (parser.present("keep-alive")) options.keepAliveMs = iiLocalLLM::parseKeepAlive(parser.get("keep-alive"));
        // Validate private credentials before hardware/driver initialization.
        namespace a = iiMultimodalAgent::agent;
        std::optional<a::ApiOptions> agentConfig;
        std::shared_ptr<const a::PermissionPolicy> agentPolicy;
        if (parser.present("agent-workspace") || parser.present("agent-state") || parser.present("agent-credentials") || parser.present("agent-allow") || parser.present("agent-graphql-config")
            || parser.present("agent-no-auto-compact") || parser.present("agent-no-project-context") || parser.present("agent-context-exclude") || parser.present("agent-no-memory")
            || parser.present("agent-no-memory-recall") || parser.present("agent-memory-recall-model") || parser.present("agent-no-memory-extraction") || parser.present("agent-no-session-history") || parser.present("agent-no-file-checkpoints") || parser.present("agent-auto-dream") || parser.present("agent-no-web-fetch") || parser.present("agent-web-model") || parser.present("agent-web-private-origin") || parser.present("agent-lsp-config") || parser.present("agent-worktree-config") || parser.present("agent-no-worktrees")
            || parser.present("agent-plugins") || parser.present("agent-mcp-config") || parser.present("agent-mcp-project") || parser.present("agent-mcp-eager")
            || parser.present("agent-apps-dir") || parser.present("agent-no-apps") || parser.present("agent-no-plan-mode") || parser.present("agent-no-user-questions") || parser.present("agent-question-preview") || parser.present("agent-no-tasks") || parser.present("agent-no-background")
            || parser.present("agent-no-skills") || parser.present("agent-skills-dir") || parser.present("agent-no-subagents") || parser.present("agent-no-teams") || parser.present("agent-no-team-task-claim") || parser.present("agent-subagent-options")
            || parser.present("agent-multimodal") || parser.present("agent-profiles") || parser.present("no-agent-profiles") || parser.present("agent-permission-settings") || parser.present("agent-permission-requests") || parser.present("agent-procedures") || parser.present("agent-decision") || parser.present("agent-add-dir") || parser.present("agent-hooks")) {
            if (parser.present("agent-apps-dir") && parser.present("agent-no-apps"))
                throw std::runtime_error("--agent-apps-dir and --agent-no-apps cannot be combined");
            if (parser.present("agent-apps-dir") && parser.get("agent-apps-dir").empty())
                throw std::runtime_error("--agent-apps-dir requires a nonempty directory");
            if (!parser.present("agent-workspace") || !parser.present("agent-state") || !parser.present("agent-credentials"))
                throw std::runtime_error("Agent API requires --agent-workspace, --agent-state and --agent-credentials together");
            a::ApiOptions config; config.workingDirectory = iiFileProvider::fsio::PathInfo(parser.get("agent-workspace")).canonical();
            const auto credentials = iiFileProvider::fsio::PathInfo(parser.get("agent-credentials")).canonical();
            const auto prefix = config.workingDirectory.ends_with('/') ? config.workingDirectory : config.workingDirectory + '/';
            if (config.workingDirectory.empty() || credentials == config.workingDirectory || credentials.starts_with(prefix))
                throw std::runtime_error("Agent workspace must exist and the credential file must be outside it");
            
            const auto document = ii::json::read_document(iiLocalLLMClient::readPrivateFile(parser.get("agent-credentials"))).value_or(ii::json::Item{});
            if (!document.is_object()) throw std::runtime_error("Agent credentials must be a JSON object");
            const auto entries = document.object();
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if (!it->second.is_text()) throw std::runtime_error("Agent credentials must map client IDs to strings");
                config.clientTokens.emplace(it->first, it->second.text());
            }
            config.stateDirectory = parser.get("agent-state");
            config.engine.compaction.automatic = !parser.present("agent-no-auto-compact");
            config.engine.taskToolsEnabled = !parser.present("agent-no-tasks");
            config.engine.planToolsEnabled = !parser.present("agent-no-plan-mode");
            config.engine.userQuestionsEnabled = !parser.present("agent-no-user-questions");
            config.engine.projectMemoryEnabled = !parser.present("agent-no-memory");
            config.engine.memoryRecall.enabled = !parser.present("agent-no-memory-recall");
            config.engine.memoryExtraction.enabled = !parser.present("agent-no-memory-extraction");
            config.engine.sessionHistoryEnabled = !parser.present("agent-no-session-history");
            config.engine.fileCheckpointsEnabled = !parser.present("agent-no-file-checkpoints");
            config.engine.worktrees.enabled=!parser.present("agent-no-worktrees");
            if(parser.present("agent-worktree-config")) {
                if(parser.present("agent-no-worktrees"))throw std::runtime_error("Worktree configuration conflicts with disabled worktrees");
                const auto json=ii::json::read_document(iiLocalLLMClient::readPrivateFile(parser.get("agent-worktree-config"))).value_or(ii::json::Item{});
                if(!json.is_object())throw std::runtime_error("Invalid worktree host configuration");
                config.engine.worktrees=a::worktreeOptionsFromJson(json.object());
            }
            if(parser.present("agent-lsp-config")) {
                const auto json=ii::json::read_document(iiLocalLLMClient::readPrivateFile(parser.get("agent-lsp-config"))).value_or(ii::json::Item{});
                if(!json.is_object())throw std::runtime_error("Invalid LSP host configuration");
                config.engine.lsp=a::lspOptionsFromJson(json.object());
            }
            config.engine.webFetchEnabled = !parser.present("agent-no-web-fetch");
            config.engine.webFetch.model = parser.get("agent-web-model");
            config.engine.webFetch.privateOrigins = parser.values("agent-web-private-origin");
            config.engine.memoryDream.automatic = parser.present("agent-auto-dream");
            config.engine.memoryRecall.model = parser.get("agent-memory-recall-model");
            config.engine.userQuestions.previewFormat = parser.get("agent-question-preview");
            config.engine.skills.enabled = !parser.present("agent-no-skills");
            config.engine.skills.directories = parser.values("agent-skills-dir");
            config.subagentsEnabled = !parser.present("agent-no-subagents");
            config.subagents = iiLocalLLMClient::profileConfig(parser.get("agent-profiles"),parser.present("no-agent-profiles"));
            a::discoverAgentProfiles(config.workingDirectory,config.subagents.profiles);
            if (parser.present("agent-subagent-options")) {
                
                const auto generation = ii::json::read_document(iiLocalLLMClient::readPrivateFile(parser.get("agent-subagent-options"))).value_or(ii::json::Item{});
                if (!generation.is_object())
                    throw std::runtime_error("--agent-subagent-options must contain a JSON GenerationOptions object");
                config.subagents.generation = iiLocalLLM::generationOptionsFromJson(generation.object());
            }
            config.teamsEnabled=!parser.present("agent-no-teams");
            config.teams.autoClaimTasks=!parser.present("agent-no-team-task-claim");
            config.teams.profiles=config.subagents.profiles;config.teams.definitions=config.subagents.definitions;
            config.teams.allowedModels=config.subagents.allowedModels;config.teams.modelAliases=config.subagents.modelAliases;config.teams.generation=config.subagents.generation;
            config.engine.projectContext.enabled = !parser.present("agent-no-project-context");
            config.engine.projectContext.excludes = parser.values("agent-context-exclude");
            // Bound agent dispatch separately from HTTP response admission.
            config.maxConcurrentRequests = 6; config.maxQueuedRequests = 0;
            if(parser.present("agent-permission-settings")&&parser.get("agent-permission-settings").empty())
                throw std::runtime_error("--agent-permission-settings requires a file");
            std::vector<a::PermissionRule> rules;
            for(const auto& value:parser.values("agent-allow"))rules.push_back({value,a::PermissionBehavior::Allow});
            if(parser.present("agent-permission-requests")&&parser.get("agent-permission-requests").empty())throw std::runtime_error("--agent-permission-requests requires a file");
            config.permissionRequests=iiLocalLLMClient::permissionRequestsConfig(parser.get("agent-permission-requests"),config.workingDirectory);
            if(parser.present("agent-procedures")&&parser.get("agent-procedures").empty())throw std::runtime_error("--agent-procedures requires a file");
            config.procedures=iiLocalLLMClient::proceduresConfig(parser.get("agent-procedures"),config.workingDirectory);
            if(parser.present("agent-decision")&&parser.get("agent-decision").empty())throw std::runtime_error("--agent-decision requires a file");
            config.engine.decision=iiLocalLLMClient::decisionConfig(parser.get("agent-decision"),config.workingDirectory);
            if(parser.present("agent-multimodal") && parser.get("agent-multimodal").empty())throw std::runtime_error("--agent-multimodal requires a file");
            config.engine.multimodal=iiLocalLLMClient::multimodalConfig(parser.get("agent-multimodal"),config.workingDirectory);
            agentPolicy=iiLocalLLMClient::permissionConfig(parser.get("agent-permission-settings"),config.workingDirectory,rules,{},parser.values("agent-add-dir"),config.permissionRequests?a::PermissionMode::Default:a::PermissionMode::DontAsk);
            if(parser.present("agent-hooks")&&parser.get("agent-hooks").empty())throw std::runtime_error("--agent-hooks requires a file");
            config.engine.hooks=iiLocalLLMClient::commandHookConfig(parser.get("agent-hooks"),config.workingDirectory);
            agentConfig = std::move(config);
        }
        iiLocalLLM::Service service(options, {parser.get(std::string("mlx-python")), worker});
        if (parser.present(std::string("hardware"))) {
            std::cout << ii::json::serialize(iiLocalLLM::hardwareObject(service.hardware())).data();
            return 0;
        }
        for (const auto& directory : parser.values(std::string("install"))) {
            const auto model = service.installModel(directory).get();
            std::cout << ii::json::serialize(iiLocalLLM::modelRecordObject(model)).data() << std::endl;
        }
        if (parser.present("install") && !parser.present("socket") && !parser.present("http-port")) return 0;
        if (parser.present(std::string("config"))) {
            const auto configPath = parser.get(std::string("config"));
            const auto bytes=iiFileProvider::native::File::read(iiFileProvider::fsio::path(configPath),1024*1024);
            const auto document=ii::json::read_document(bytes).value_or(ii::json::Item{});
            if (!document.is_object()
                || !document.object().field("models").is_array())
                throw std::runtime_error("Config must contain a models array");
            for (const auto& value : document.object().field("models").array()) {
                if (!value.is_object()) throw std::runtime_error("Model must be an object");
                const auto o = value.object();
                for (auto it = o.begin(); it != o.end(); ++it) {
                    if (it->first != std::string("model")
                        && it->first != std::string("context_tokens") && it->first != std::string("options") && it->first != std::string("keep_alive"))
                        throw iiLocalLLM::Error(iiLocalLLM::ErrorCode::InvalidArgument,
                            std::string("Unknown model field; execution is selected by the service: ") + it->first);
                }
                const auto ctx = o.field("context_tokens");
                if (!ctx.missing() && (!ctx.is_number() || ctx.number() != ctx.int32() || ctx.int32() < 0 || ctx.int32() > 1024 * 1024))
                    throw std::runtime_error("context_tokens must be an integer in [0, 1048576]");
                if (o.contains("options") && !o.field("options").is_object())
                    throw std::runtime_error("options must be an object");
                const auto model = service.loadModel({required(o, std::string("model")),
                    ctx.int32(0), o.field("options").object(), iiLocalLLM::parseKeepAlive(o.field("keep_alive"))}).get();
                std::cout << "Model " << model.model.uri << ": "
                    << ii::json::serialize(iiLocalLLM::executionObject(model.execution)).data() << std::endl;
            }
        }
        std::shared_ptr<iiMultimodalAgent::agent::Api> agent;
        if (agentConfig) {
            std::shared_ptr<a::ShellTasks> shells;
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
            if (!parser.present("agent-no-background")) shells = std::make_shared<a::ShellTasks>(agentConfig->workingDirectory,
                iiFileProvider::fsio::PathInfo(agentConfig->stateDirectory).join("shells"));
#endif
            a::McpConnectionOptions connections; connections.workingDirectory = agentConfig->workingDirectory;
            for (const auto& path : parser.values("agent-mcp-config")) connections.configFiles.push_back(iiFileProvider::fsio::PathInfo(path).absolute());
            if (parser.present("agent-mcp-project")) connections.configFiles.push_back(".mcp.json");
            connections.deferTools = !parser.present("agent-mcp-eager");
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
            if (!parser.present("agent-no-apps")) connections.localApplicationsDirectory = iiMultimodalAgent::mcp::localApplicationsDirectory();
#endif
            if (parser.present("agent-apps-dir")) connections.localApplicationsDirectory = iiFileProvider::fsio::PathInfo(parser.get("agent-apps-dir")).absolute();
            std::vector<std::string> privatePaths{agentConfig->stateDirectory};
            if(parser.present("agent-plugins")){
                if(parser.get("agent-plugins").empty())throw std::runtime_error("--agent-plugins requires a store");
                a::PluginStore store({iiFileProvider::fsio::PathInfo(parser.get("agent-plugins")).absolute()});
                a::CommandHookOptions hooks;hooks.workingDirectory=agentConfig->workingDirectory;
                auto runtime=std::make_shared<a::PluginRuntime>(store.snapshot(),hooks);
                a::PluginRuntime::attach(agentConfig->engine,agentConfig->subagents.profiles,connections,runtime);
                agentConfig->teams.profiles=agentConfig->subagents.profiles;privatePaths.push_back(store.directory());
            }
            for(const auto& key:{"agent-multimodal","agent-graphql-config","agent-credentials","agent-permission-settings","agent-permission-requests","agent-procedures","agent-decision","agent-profiles","agent-subagent-options","agent-hooks","agent-lsp-config","agent-worktree-config"})
                if(parser.present(key))privatePaths.push_back(parser.get(key));
            for(const auto& file:connections.configFiles)privatePaths.push_back(iiFileProvider::fsio::path(file).is_absolute()?file:iiFileProvider::fsio::PathInfo(agentConfig->workingDirectory).join(file));
            if(!connections.localApplicationsDirectory.empty())privatePaths.push_back(connections.localApplicationsDirectory);
            agentConfig->engine.lsp.protectedPaths=privatePaths;
            auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, agentConfig->workingDirectory, shells,privatePaths);
            if(parser.present("agent-graphql-config"))registry->add(a::graphQLTool(iiLocalLLMClient::graphQLConfig(parser.get("agent-graphql-config"),agentConfig->workingDirectory)));
            if (!connections.inlineServers.empty() || !connections.configFiles.empty() || !connections.localApplicationsDirectory.empty())
                agentConfig->mcp = std::make_shared<a::McpConnections>(registry, std::move(connections));
            agent = std::make_shared<a::Api>(std::make_shared<a::ServiceModel>(service), registry, agentPolicy, std::move(*agentConfig));
        }
        iiLocalLLM::LocalIpcServer server(service); server.setRpcHandler(agent);
        if (parser.present(std::string("socket")) || !parser.present(std::string("http-port"))) {
            if (!server.listen(parser.present("socket") ? parser.get("socket") : iiLocalLLMClient::defaultEndpoint())) throw std::runtime_error(server.errorString());
            std::cout << "iiLocalLLM listening: " << server.serverName() << std::endl;
        }
        iiLocalLLM::HttpApiServer http(service, httpOptions); http.setRpcHandler(agent);
        if (parser.present(std::string("http-port"))) {
            bool valid = false;
            const auto port = agent_text::decimal<unsigned>(parser.get("http-port"),&valid);
            if (!valid || port > 65535) throw std::runtime_error("http-port must be an integer in [0, 65535]");
            if (!http.listen(std::uint16_t(port))) throw std::runtime_error(http.errorString());
            std::cout << "iiLocalLLM HTTP: http://127.0.0.1:" << http.port() << std::endl;
        }
        std::signal(SIGINT, interrupt); std::signal(SIGTERM, interrupt);
        while(!interrupted)std::this_thread::sleep_for(std::chrono::milliseconds(100));
        http.close();server.close();return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
