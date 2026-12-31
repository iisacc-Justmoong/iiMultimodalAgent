#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include <iiSDKCore/Core/Text/Arguments.h>
#include <iiSDKCore/Core/Text/Number.h>
#include <set>
#include <AgentText.h>
#include <iiFileProviderCompatibility.h>
#include <PathInfo.h>
#include <cassert>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <memory>
#include "iiMultimodalAgent/agent/McpServer.h"
#include "iiMultimodalAgent/agent/McpConnections.h"
#include "iiMultimodalAgent/agent/PluginRuntime.h"
#include "iiMultimodalAgent/agent/ShellTasks.h"
#include "iiMultimodalAgent/agent/Subagents.h"
#include "iiMultimodalAgent/agent/Teams.h"
#include "iiMultimodalAgent/mcp/LocalApplications.h"
#include "iiMultimodalAgent/mcp/HttpServer.h"
#include "McpCredentials.h"
#include "AgentProfileConfig.h"
#include "PermissionSettingsConfig.h"
#include "PermissionRequestsConfig.h"
#include "ProceduresConfig.h"
#include "DecisionConfig.h"
#include "MultimodalConfig.h"
#include "GraphQLConfig.h"
#include "CommandHookConfig.h"
#include <cmath>
#include <csignal>
#include <iostream>
#include <atomic>
#include <thread>
namespace {
std::atomic_bool interrupted=false;
static_assert(std::atomic_bool::is_always_lock_free);
void interrupt(int) { interrupted.store(true,std::memory_order_relaxed); }
}

int main(int argc, char** argv) {
    try {
        const std::vector<ii::core::Option> optionsSpec={
            {"help","Display usage","","","h"},{"version","Display version","","","v"},
            {"workspace", "Existing workspace to expose.", "path", "", "w"},
        {"allow", "Allow a tool permission rule, e.g. Write(src/**), Bash(git status:*) or Skill(review); repeat for more rules. Read-only tools are allowed by default.", "pattern"},
        {"permission-settings", "Private host configuration outside the workspace for layered permission settings.", "file"},
        {"permission-requests", "Private host JSON outside the workspace enabling app permission requests.", "file"},
        {"procedures", "Private host JSON selecting procedure returns for app intervention.", "file"},
        {"multimodal-config", "Private host image/audio/speech configuration; requires --model.", "file"},
        {"graphql-config", "Private host GraphQL endpoint configuration outside the workspace.", "file"},
        {"decision", "Private host JSON with quantitative success, gain, loss and cost profiles.", "file"},
        {"add-dir", "Additional file working directory; repeat. Does not enable disk settings without --permission-settings.", "directory"},
        {"hooks", "Private command/HTTP/prompt/agent hook JSON configuration outside the workspace.", "file"},
        {"mcp-config", "Host-authorized MCP configuration file; repeat in increasing priority.", "file"},
        {"plugins", "Private local plugin store; requires --model and applies at startup.", "directory"},
        {"mcp-project", "Load workspace/.mcp.json after explicit MCP configuration files."},
        {"mcp-eager", "Publish all configured MCP tools to the agent without ToolSearch."},
        {"apps-dir", "Private registry of running local application MCP endpoints.", "directory"},
        {"no-apps", "Disable discovery of running local applications."},
        {"no-plan-mode", "Disable session planning and review tools."},
        {"no-user-questions", "Disable AskUserQuestion."},
        {"no-memory", "Disable persistent project memory context and file access."},
        {"no-memory-recall", "Disable model-ranked project memory recall."},
        {"no-memory-extraction", "Disable automatic project memory extraction after main-agent responses."},
        {"no-session-history", "Disable owned session transcript search."},
        {"no-file-checkpoints", "Disable native file checkpoints and rewind controls."},
        {"no-worktrees", "Disable owned worktree lifecycle tools."},
        {"worktree-config", "Private host JSON for worktree storage, base ref and sparse paths.", "file"},
        {"lsp-config", "Private host JSON configuring local language servers; requires --model.", "file"},
        {"no-web-fetch", "Disable anonymous web page fetching and local extraction."},
        {"web-model", "Local WebFetch extraction model (default: session model).", "model"},
        {"web-private-origin", "Trusted exact private web origin; repeat. Still requires WebFetch domain permission.", "origin"},
        {"auto-dream", "Enable automatic project memory consolidation after eligible main-agent responses."},
        {"memory-recall-model", "Local selector model (default: conversation model).", "model"},
        {"question-preview", "User question preview format (markdown or html).", "format", "markdown"},
        {"no-tasks", "Disable persistent task and todo tools."},
        {"no-skills", "Disable local skill discovery and invocation in the agent."},
        {"no-subagents", "Disable delegated local agent execution."},
        {"no-teams", "Disable persistent local teammates and team messaging."},
        {"no-team-task-claim", "Disable automatic shared-task assignment to local teammates."},
        {"agent-profiles", "Private JSON host configuration for profile directories, overrides and model grants.", "file"},
        {"no-agent-profiles", "Disable agent profile file discovery; retain general-purpose."},
        {"skills-dir", "Additional host-authorized skills directory; repeat in highest-priority-first order.", "directory"},
        {"no-background", "Disable background shell execution and its control tools."},
        {"artifacts", "Directory for large tool results.", "path"},
        {"model", "Enable the local agent using an installed model:// URI.", "uri"},
        {"models", "Installed model catalog directory; required with --model.", "path"},
        {"model-options", "Private JSON model load options outside the workspace; preload --model before serving.", "file"},
        {"sessions", "Agent transcript directory (default: workspace/.iilocal-llm/sessions).", "path"},
        {"http-port", "Serve Streamable HTTP on 127.0.0.1/mcp; 0 selects an available port.", "port"},
        {"max-streams", "Maximum ordinary HTTP response streams in flight (1..256).", "count", "64"},
        {"max-control-streams", "Separate active and per-session retained HTTP control stream limit (1..64).", "count", "4"},
        {"max-streams-per-session", "Retained ordinary HTTP streams per session, including background (2..4096).", "count", "64"},
        {"credentials", "Private JSON client-ID/token file outside the workspace; required with --http-port.", "path"},
        {"state", "Private directory disjoint from the workspace; required for HTTP and subagents.", "path"},
        {"origin", "Additional exact browser origin allowed by HTTP; repeat for more origins.", "origin"},
        {"context", "Local model context tokens.", "tokens", "4096"},
        {"max-tokens", "Generated tokens per agent turn.", "tokens", "512"},
        {"temperature", "Agent sampling temperature.", "number", "0.7"},
        {"request-timeout", "Maximum MCP request duration in milliseconds.", "milliseconds", "60000"}};
        const auto parser=ii::core::parse_arguments(std::vector<std::string>(argv+1,argv+argc),optionsSpec);
        if(parser.present("version")) {std::cout<<"iimagent-mcp "<<IILOCALLLM_APP_VERSION<<'\n';return 0;}
        if(parser.present("help")){
            std::cout<<"Agent MCP stdio or authenticated HTTP server\n"<<ii::core::option_help(optionsSpec);
            return parser.present("help")?0:2;
        }
        if (parser.present("apps-dir") && parser.present("no-apps"))
            throw std::runtime_error("--apps-dir and --no-apps cannot be combined");
        if (parser.present("apps-dir") && parser.get("apps-dir").empty())
            throw std::runtime_error("--apps-dir requires a nonempty directory");
        const auto workspace = iiFileProvider::fsio::PathInfo(parser.get("workspace")).canonical();
        if (!parser.present("workspace") || workspace.empty() || !iiFileProvider::fsio::PathInfo(workspace).directory())
            throw iiLocalLLM::Error(iiLocalLLM::ErrorCode::InvalidArgument, "--workspace must name an existing directory");
        ii::json::Object modelOptions;
        if (parser.present("model-options")) {
            if (!parser.present("model") || !parser.present("models"))
                throw std::runtime_error("--model-options requires --model and --models");
            // Validate the host-owned file before creating Service or its catalog.
            // Report only the option name, never backend values or file contents.
            try {
                const auto path = parser.get("model-options");
                const auto canonical = iiFileProvider::fsio::PathInfo(path).canonical();
                if (canonical.empty() || iiLocalLLMClient::containsPath(workspace, canonical))
                    throw std::runtime_error("Model options must be outside the workspace");
                
                const auto document = ii::json::read_document(iiLocalLLMClient::readPrivateFile(path)).value_or(ii::json::Item{});
                if (!document.is_object())
                    throw std::runtime_error("Model options must be a JSON object");
                modelOptions = document.object();
            } catch (const std::exception&) {
                throw std::runtime_error("Invalid --model-options file: require a private regular JSON object file outside the workspace, at most 65536 bytes");
            }
        }
        auto profiles=iiLocalLLMClient::profileConfig(parser.get("agent-profiles"),parser.present("no-agent-profiles"));
        iiMultimodalAgent::agent::discoverAgentProfiles(workspace,profiles.profiles);
        auto positive = [&](const char* option, int maximum) { bool ok; const int value = agent_text::decimal<int>(parser.get(option),&ok);
            if (!ok || value < 1 || value > maximum) throw std::runtime_error(std::string("Invalid --") + option); return value; };
        const int contextTokens = positive("context", 1048576), maxTokens = positive("max-tokens", 1048576);
        const int timeout = positive("request-timeout", 3600000);
        const double temperature=ii::core::parse_decimal(parser.get("temperature")).value_or(-1);
        if (!std::isfinite(temperature) || temperature < 0 || temperature > 2 || maxTokens >= contextTokens)
            throw std::runtime_error("Invalid sampling or context limits");
        const bool http = parser.present("http-port");
        const auto statePath = parser.get("state");
        iiMultimodalAgent::mcp::HttpServerOptions transport;
        transport.maxStreams = positive("max-streams", 256);
        transport.maxControlStreams = positive("max-control-streams", 64);
        transport.maxStreamsPerSession = positive("max-streams-per-session", 4096);
        if (transport.maxStreamsPerSession < 2) throw std::runtime_error("Invalid --max-streams-per-session");
        if (!http && (parser.present("max-streams") || parser.present("max-control-streams") || parser.present("max-streams-per-session")))
            throw std::runtime_error("HTTP stream capacity options require --http-port");
        std::uint16_t port = 0; std::string privateState; std::unique_ptr<iiFileProvider::native::FileLease> stateLock;
        if (http) {
            if (!parser.present("credentials") || !parser.present("state"))
                throw std::runtime_error("HTTP requires --credentials and --state");
            const auto value = ii::core::parse_integer<unsigned>(parser.get("http-port")).value_or(65536);
            if (value > 65535) throw std::runtime_error("--http-port must be an integer in [0, 65535]");
            port = std::uint16_t(value);
            transport.authenticate = iiLocalLLMClient::mcpCredentials(parser.get("credentials"), workspace);
            transport.allowedOrigins = parser.values("origin");
        } else if (parser.present("credentials") || parser.present("origin")) {
            throw std::runtime_error("Credentials and origins require --http-port");
        }
        if (parser.present("state")) {
            if (parser.present("sessions") || parser.present("artifacts"))
                throw std::runtime_error("Use --state instead of --sessions or --artifacts");
            if (ii::core::trim_ascii(statePath).empty() || !iiFileProvider::fsio::ensureDirectory(statePath)) throw std::runtime_error("Cannot create MCP state directory");
            privateState = iiFileProvider::fsio::PathInfo(statePath).canonical();
            if (privateState.empty() || iiLocalLLMClient::containsPath(workspace, privateState)
                || iiLocalLLMClient::containsPath(privateState, workspace))
                throw std::runtime_error("MCP state and workspace must be disjoint");
            if (!iiFileProvider::fsio::setMode(privateState, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec))
                throw std::runtime_error("Cannot make MCP state private");
            stateLock = std::make_unique<iiFileProvider::native::FileLease>(iiFileProvider::fsio::PathInfo(privateState).join("mcp.lock")); if (!stateLock->acquire()) throw std::runtime_error("MCP state is already owned or inaccessible");
        }
        namespace a = iiMultimodalAgent::agent;
        std::vector<a::PermissionRule> rules,hostRules;
        for (const auto& value : parser.values("allow")) rules.push_back({value, a::PermissionBehavior::Allow});
        const bool agent = parser.present("model");
        if(parser.present("multimodal-config") && !agent)throw std::runtime_error("--multimodal-config requires --model");
        if(!agent&&parser.present("no-file-checkpoints"))throw std::runtime_error("--no-file-checkpoints requires --model");
        if(!agent&&(parser.present("worktree-config")||parser.present("no-worktrees")))throw std::runtime_error("Worktree options require --model");
        if(!agent&&parser.present("lsp-config"))throw std::runtime_error("--lsp-config requires --model");
        if(!agent&&parser.present("plugins"))throw std::runtime_error("--plugins requires --model");
        if(!agent&&(parser.present("web-model")||parser.present("web-private-origin")))throw std::runtime_error("WebFetch options require --model");
        if(parser.present("auto-dream")&&(!agent||parser.present("no-memory")||parser.present("no-session-history")))
            throw std::runtime_error("--auto-dream requires --model, project memory and session history");
        if (agent) {
            hostRules.push_back({"iiLocalLLM.agent.run", a::PermissionBehavior::Allow});
            hostRules.push_back({"iiLocalLLM.agent.clear", a::PermissionBehavior::Allow});
            hostRules.push_back({"iiLocalLLM.agent.fork", a::PermissionBehavior::Allow});
            hostRules.push_back({"iiLocalLLM.agent.checkpoints.create", a::PermissionBehavior::Allow});
            hostRules.push_back({"iiLocalLLM.agent.checkpoints.rewind", a::PermissionBehavior::Allow}); // Inner RewindFiles checks file policy and approval.
            // The inner native Agent/AgentStop call still evaluates host policy.
            hostRules.push_back({"iiLocalLLM.agent.agents.run", a::PermissionBehavior::Allow});
            hostRules.push_back({"iiLocalLLM.agent.agents.stop", a::PermissionBehavior::Allow});
        }
        if(parser.present("permission-settings")&&parser.get("permission-settings").empty())throw std::runtime_error("--permission-settings requires a file");
        if(parser.present("permission-requests")&&parser.get("permission-requests").empty())throw std::runtime_error("--permission-requests requires a file");
        const auto permissionRequests=iiLocalLLMClient::permissionRequestsConfig(parser.get("permission-requests"),workspace);
        if(parser.present("procedures")&&parser.get("procedures").empty())throw std::runtime_error("--procedures requires a file");
        auto procedureOptions=iiLocalLLMClient::proceduresConfig(parser.get("procedures"),workspace);
        procedureOptions.maxRecordBytes=std::min(procedureOptions.maxRecordBytes,4*1024*1024);
        if(parser.present("procedures")&&!parser.present("model"))throw std::runtime_error("--procedures requires --model");
        if(parser.present("decision")&&parser.get("decision").empty())throw std::runtime_error("--decision requires a file");
        if(parser.present("decision")&&!parser.present("model"))throw std::runtime_error("--decision requires --model");
        const auto decisionOptions=iiLocalLLMClient::decisionConfig(parser.get("decision"),workspace);
        auto policy=iiLocalLLMClient::permissionConfig(parser.get("permission-settings"),workspace,rules,hostRules,parser.values("add-dir"),permissionRequests?a::PermissionMode::Default:a::PermissionMode::DontAsk);
        if(parser.present("hooks")&&parser.get("hooks").empty())throw std::runtime_error("--hooks requires a file");
        const auto hooks=iiLocalLLMClient::commandHookConfig(parser.get("hooks"),workspace,agent);
        std::shared_ptr<a::ShellTasks> shells;
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
        if (!parser.present("no-background")) shells = std::make_shared<a::ShellTasks>(workspace,
            !privateState.empty() ? iiFileProvider::fsio::PathInfo(privateState).join("shells") : iiFileProvider::fsio::PathInfo(workspace).join(".iilocal-llm/shells"));
#endif
        a::McpConnectionOptions connectionOptions; connectionOptions.workingDirectory = workspace;
        for (const auto& path : parser.values("mcp-config")) connectionOptions.configFiles.push_back(iiFileProvider::fsio::PathInfo(path).absolute());
        if (parser.present("mcp-project")) connectionOptions.configFiles.push_back(".mcp.json");
        connectionOptions.deferTools = !parser.present("mcp-eager");
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
        if (!parser.present("no-apps")) connectionOptions.localApplicationsDirectory = iiMultimodalAgent::mcp::localApplicationsDirectory();
#endif
        if (parser.present("apps-dir")) connectionOptions.localApplicationsDirectory = iiFileProvider::fsio::PathInfo(parser.get("apps-dir")).absolute();
        std::vector<std::string> privatePaths{privateState.empty()?iiFileProvider::fsio::PathInfo(workspace).join(".iilocal-llm"):privateState};
        std::shared_ptr<a::PluginRuntime> plugins;
        if(parser.present("plugins")){
            if(parser.get("plugins").empty())throw std::runtime_error("--plugins requires a store");
            a::PluginStore store({iiFileProvider::fsio::PathInfo(parser.get("plugins")).absolute()});
            a::CommandHookOptions hooks;hooks.workingDirectory=workspace;
            plugins=std::make_shared<a::PluginRuntime>(store.snapshot(),hooks);privatePaths.push_back(store.directory());
        }
        for(const auto& key:{"credentials","permission-settings","permission-requests","procedures","decision","multimodal-config","graphql-config","agent-profiles","model-options","sessions","artifacts","hooks","lsp-config","worktree-config"})
            if(parser.present(key))privatePaths.push_back(parser.get(key));
        for(const auto& file:connectionOptions.configFiles)privatePaths.push_back(iiFileProvider::fsio::path(file).is_absolute()?file:iiFileProvider::fsio::PathInfo(workspace).join(file));
        if(!connectionOptions.localApplicationsDirectory.empty())privatePaths.push_back(connectionOptions.localApplicationsDirectory);
        auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, workspace, shells,privatePaths);
        if(parser.present("graphql-config"))registry->add(a::graphQLTool(iiLocalLLMClient::graphQLConfig(parser.get("graphql-config"),workspace)));
        std::unique_ptr<a::McpConnections> connections;
        if (!plugins && (!connectionOptions.configFiles.empty() || !connectionOptions.localApplicationsDirectory.empty()))
            connections = std::make_unique<a::McpConnections>(registry, std::move(connectionOptions));
        std::unique_ptr<iiLocalLLM::Service> service;
        a::McpServerOptions options; options.workingDirectory = workspace; options.appId = "com.iisacc.iiLocalLLM";
        options.tools.hooks=hooks;
        options.permissionRequests=permissionRequests;
        options.artifactsDirectory = !privateState.empty() ? iiFileProvider::fsio::PathInfo(privateState).join("artifacts")
            : parser.present("artifacts") ? parser.get("artifacts") : iiFileProvider::fsio::PathInfo(workspace).join(".iilocal-llm/artifacts");
        if (agent) {
            if (!parser.present("models") || !parser.get("model").starts_with("model://")) throw std::runtime_error("--model requires a model:// URI and --models catalog");
            iiLocalLLM::ServiceOptions serviceOptions; serviceOptions.modelsDirectory = parser.get("models"); serviceOptions.defaultContextTokens = contextTokens;
            service = std::make_unique<iiLocalLLM::Service>(serviceOptions);
            if (parser.present("model-options"))
                (void)service->loadModel({parser.get("model"), contextTokens, modelOptions}).get();
            a::EngineOptions engineOptions;
            engineOptions.decision=decisionOptions;
            engineOptions.procedures=std::make_shared<a::Procedures>(procedureOptions);
            engineOptions.hooks=hooks;
            engineOptions.taskToolsEnabled = !parser.present("no-tasks");
            engineOptions.planToolsEnabled = !parser.present("no-plan-mode");
            engineOptions.userQuestionsEnabled = !parser.present("no-user-questions");
            engineOptions.projectMemoryEnabled = !parser.present("no-memory");
            engineOptions.memoryRecall.enabled = !parser.present("no-memory-recall");
            engineOptions.memoryExtraction.enabled = !parser.present("no-memory-extraction");
            engineOptions.sessionHistoryEnabled = !parser.present("no-session-history");
            engineOptions.fileCheckpointsEnabled = !parser.present("no-file-checkpoints");
            engineOptions.worktrees.enabled=!parser.present("no-worktrees");
            if(parser.present("worktree-config")) {
                if(parser.present("no-worktrees"))throw std::runtime_error("Worktree configuration conflicts with disabled worktrees");
                const auto json=ii::json::read_document(iiLocalLLMClient::readPrivateFile(parser.get("worktree-config"))).value_or(ii::json::Item{});
                if(!json.is_object())throw std::runtime_error("Invalid worktree host configuration");
                engineOptions.worktrees=a::worktreeOptionsFromJson(json.object());
            }
            if(parser.present("lsp-config")) {
                const auto json=ii::json::read_document(iiLocalLLMClient::readPrivateFile(parser.get("lsp-config"))).value_or(ii::json::Item{});
                if(!json.is_object())throw std::runtime_error("Invalid LSP host configuration");
                engineOptions.lsp=a::lspOptionsFromJson(json.object());
            }
            engineOptions.lsp.protectedPaths=privatePaths;
            engineOptions.webFetchEnabled = !parser.present("no-web-fetch");
            engineOptions.webFetch.model = parser.get("web-model");
            engineOptions.webFetch.privateOrigins = parser.values("web-private-origin");
            engineOptions.memoryDream.automatic = parser.present("auto-dream");
            engineOptions.memoryRecall.model = parser.get("memory-recall-model");
            engineOptions.userQuestions.previewFormat = parser.get("question-preview");
            engineOptions.skills.enabled = !parser.present("no-skills");
            engineOptions.skills.directories = parser.values("skills-dir");
            engineOptions.sessionsDirectory = !privateState.empty() ? iiFileProvider::fsio::PathInfo(privateState).join("sessions")
                : parser.present("sessions") ? parser.get("sessions") : iiFileProvider::fsio::PathInfo(workspace).join(".iilocal-llm/sessions");
            if(parser.present("multimodal-config")) {
                if(parser.get("multimodal-config").empty())throw std::runtime_error("--multimodal-config requires a file");
                engineOptions.multimodal=iiLocalLLMClient::multimodalConfig(parser.get("multimodal-config"),workspace);
                const auto generated=iiFileProvider::fsio::PathInfo(engineOptions.sessionsDirectory).join("generated");
                if(!iiFileProvider::fsio::ensureDirectory(generated))throw std::runtime_error("Cannot create generated media directory");
                engineOptions.multimodal.outputDirectory=iiFileProvider::fsio::path(generated);
            }
            auto model = std::make_shared<a::ServiceModel>(*service);
            if(plugins){
                a::PluginRuntime::attach(engineOptions,profiles.profiles,connectionOptions,plugins);
                connections=std::make_unique<a::McpConnections>(registry,std::move(connectionOptions));
                options.tools.hooks=engineOptions.hooks;
            }
            if (!privateState.empty() && !parser.present("no-subagents")) {
                auto subagents=profiles; subagents.workingDirectory = workspace;
                subagents.stateDirectory = iiFileProvider::fsio::PathInfo(privateState).join("subagents");
                subagents.maxRuntimeMs = timeout; subagents.generation.maxTokens = maxTokens; subagents.generation.temperature = temperature;
                a::Subagents::attach(engineOptions,std::make_shared<a::Subagents>(model, registry, policy, engineOptions, subagents));
            }
            if(!privateState.empty()&&!parser.present("no-teams")){
                a::TeamsOptions config;config.workingDirectory=workspace;config.profiles=profiles.profiles;config.definitions=profiles.definitions;
                config.autoClaimTasks=!parser.present("no-team-task-claim");
                config.allowedModels=profiles.allowedModels;config.modelAliases=profiles.modelAliases;config.maxRuntimeMs=timeout;config.generation.maxTokens=maxTokens;config.generation.temperature=temperature;
                a::Teams::attach(engineOptions,std::make_shared<a::Teams>(model,registry,policy,engineOptions,config));
            }
            options.engine = std::make_shared<a::Engine>(model, registry, policy, engineOptions);
            options.model = parser.get("model"); options.generation.maxTokens = maxTokens; options.generation.temperature = temperature;
        }
        if (!agent && !parser.present("no-tasks"))
            options.taskStore = std::make_shared<a::TaskStore>(!privateState.empty() ? iiFileProvider::fsio::PathInfo(privateState).join("tasks")
                : iiFileProvider::fsio::PathInfo(workspace).join(".iilocal-llm/tasks"));
        auto server = a::mcpServerOptions(registry, policy, std::move(options)); server.requestTimeoutMs = timeout;
        if (http) {
            // All configured clients share this explicitly selected workspace
            // and policy. Reuse the bridge's cross-connection tool locks.
            iiMultimodalAgent::mcp::HttpServer listener([server](const std::string&) { return server; }, std::move(transport));
            if (!listener.listen(port)) throw std::runtime_error(listener.errorString());
            std::cout << ii::json::serialize(ii::json::Object{{"endpoint", listener.endpoint()}}).data() << std::endl;
            std::signal(SIGINT, interrupt); std::signal(SIGTERM, interrupt);
            while(!interrupted)std::this_thread::sleep_for(std::chrono::milliseconds(100));
            listener.close();return 0;
        }
        std::signal(SIGINT, interrupt);std::signal(SIGTERM, interrupt);
        iiLocalLLM::CancellationToken cancellation;
        std::jthread shutdown([&](std::stop_token stop) {
            while(!stop.stop_requested()&&!interrupted.load(std::memory_order_relaxed))std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if(interrupted.load(std::memory_order_relaxed))cancellation.cancel();
        });
        iiMultimodalAgent::mcp::serveStdio(std::move(server),cancellation);
        return 0;
    } catch (const std::exception& e) { std::cerr << "iillm-mcp: " << e.what() << '\n'; return 1; }
}
