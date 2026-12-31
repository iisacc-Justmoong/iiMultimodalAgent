#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <vector>
#include <AgentFiles.h>
#include <RequestId.h>
#include "iiMultimodalAgent/agent/Engine.h"
#include "iiMultimodalAgent/agent/McpTools.h"
#include "iiMultimodalAgent/agent/McpConnections.h"
#include "iiMultimodalAgent/agent/CommandHooks.h"
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
int main(int argc, char** argv) {
    
    const bool catalog = argc == 7 && std::string(argv[1]) == "--catalog"
        && std::string(argv[6]) == "--thinking-control";
    if (!catalog && argc != 2 && argc != 4 && argc != 5) return 2;
    const bool remote = argc >= 4;
    const bool outputHook = argc == 5 && std::string(argv[4]) == "--mcp-output-hook";
    const bool configured = catalog || (argc == 5 && !outputHook);
    const bool discovery = catalog || (argc == 5 && std::string(argv[4]) == "--discovery");
    if (configured && !discovery && std::string(argv[4]) != "--configured-eager") return 2;
    try {
        agent_ctest::Workspace root;
        if (!root.isValid()) throw std::runtime_error("Cannot create native agent fixture");
        ModelManifest model{"agent-fixture", "qwen2", "gguf", "Q4_K_M", 32768, {"text-generation", "chat"}, "model.gguf",
            {{"model.gguf", 491400032, "74a4da8c9fdbcd15bd1f6d01d621410d31c6fc00986f5eb687824e7b93d7a9db"}}};
        std::string source;
        if (catalog) {
            const auto uri = std::string(argv[3]);
            source = iiFileProvider::fsio::PathInfo(std::string(argv[2])).join(modelId(uri));
            iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(source).join("manifest.json"));
            if (!agent_files::openRead(file,filePathForIO) || file.size() > 1024 * 1024) throw std::runtime_error("Cannot read model manifest");
            model = parseModelManifest(ii::json::read_document(agent_files::read(file,file.size())).value_or(ii::json::Item{}).object());
            if (modelUri(model.id) != uri) throw std::runtime_error("Model identity mismatch");
        }
        const auto modelRoot = root.join("Models/" + model.id); iiFileProvider::fsio::ensureDirectory(modelRoot);
        for (const auto& file : model.files) {
            const auto from = catalog ? iiFileProvider::fsio::PathInfo(source).join(file.path) : std::string(argv[1]);
            const auto to = iiFileProvider::fsio::PathInfo(modelRoot).join(file.path); iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(to).parent());
            std::error_code error; std::filesystem::create_hard_link(from, to, error);
            if (error && !agent_ctest::copy(from, to)) throw std::runtime_error("Cannot provision fixture weights");
        }
        iiFileProvider::native::Device metadata(false); const auto metadataPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(modelRoot).join("manifest.json"));
        if (!agent_files::openWrite(metadata,metadataPathForIO) || agent_files::write(metadata,ii::json::serialize(manifestObject(model))) < 1)
            throw std::runtime_error("Cannot create fixture manifest");
        metadata.close();
        const auto workspace = root.join("workspace"); iiFileProvider::fsio::ensureDirectory(workspace);
        // Keep the observed faithfulness regression as well as a new unpredictable
        // value. Neither value is placed in the prompt or the tool schema.
        const std::vector<std::string> secrets{"LOCAL_8a6b9c10f8d2", "LOCAL_" + agent_ctest::uniqueSuffix().substr(0,12)};
        iiFileProvider::native::Device input(false); const auto inputPathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(workspace).join("secret.txt"));
        ServiceOptions serviceOptions; serviceOptions.modelsDirectory = root.join("Models");
        Service service(serviceOptions);
        const auto uri = modelUri(model.id);
        ModelLoadRequest load{uri, catalog ? 8192 : 4096};
        if (catalog) load.options = {{"enable_thinking", false}, {"tool_grammar", false}};
        (void)service.loadModel(load).get();
        auto registry = std::make_shared<a::ToolRegistry>();
        std::unique_ptr<a::McpConnections> connections;
        std::string toolName = "Read";
        if (configured) {
            const auto path = root.join("mcp.json"); iiFileProvider::native::Device config(false); const auto configPathForIO=iiFileProvider::fsio::path(path);
            if (!agent_files::openWrite(config,configPathForIO)) throw std::runtime_error("Cannot write MCP fixture config");
            agent_files::write(config,ii::json::serialize(ii::json::Object{{"mcpServers", ii::json::Object{{"fixture", ii::json::Object{
                {"command", std::string(argv[catalog ? 4 : 2])}, {"args", ii::json::Array{"-B", std::string(argv[catalog ? 5 : 3]), input.name()}},
                {"appId", "com.iisacc.fixture"}, {"initializeTimeoutMs", 60000}}}}}})); config.close();
            a::McpConnectionOptions o; o.workingDirectory = workspace; o.configFiles = {path};
            o.deferTools = discovery;
            connections = std::make_unique<a::McpConnections>(registry, o);
            const auto connectionState = connections->status();
            if (connectionState.empty() || connectionState.front().object().field("state") != "ready")
                throw std::runtime_error("Configured MCP peer did not connect: " + ii::json::serialize(connectionState));
            toolName = "mcp__fixture__read_secret";
        } else if (remote) {
            mcp::StdioOptions transport; transport.program = std::string(argv[2]);
            transport.arguments = {"-B", std::string(argv[3]), input.name()};
            // The pinned Python oracle can cold-import for more than 10 seconds
            // on external storage; production/default timeout tests stay separate.
            transport.initializeTimeoutMs = 60000;
            auto client = std::make_shared<mcp::StdioClient>(transport);
            toolName = "mcp__fixture__read_secret";
            for (auto tool : a::mcpTools(client, {"fixture", "com.iisacc.fixture", true}))
                if (tool.definition.name == toolName) registry->add(std::move(tool));
        } else {
            a::registerWorkspaceTools(*registry, workspace);
            for (const auto& tool : registry->definitions()) if (tool.name != toolName) registry->remove(tool.name);
        }
        a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = root.join("sessions");
        std::string expectedOriginal;
        int replacedObservations=0;
        if(outputHook) {
            a::CommandHookOptions hooks;hooks.workingDirectory=workspace;
            a::CommandHooks commands({{"hooks",ii::json::Object{{"PostToolUse",ii::json::Array{ii::json::Object{{"matcher",toolName},
                {"hooks",ii::json::Array{ii::json::Object{{"type","command"},{"command","cat post-output.json"}}}}}}}}}},hooks);
            options.hooks.push_back([&,callback=commands.callback()](const a::HookInput& input,const CancellationToken& token) {
                if(input.kind==a::HookKind::AfterTool&&!input.result.isError) {
                    if(input.result.data["value"]!=expectedOriginal)throw std::runtime_error("MCP original result was not observed by hook");
                    ++replacedObservations;
                }
                return callback(input,token);
            });
        }
        a::Engine engine(std::make_shared<a::ServiceModel>(service), registry, std::make_shared<a::RulePolicy>(
            a::PermissionMode::DontAsk, std::vector<a::PermissionRule>{{toolName, a::PermissionBehavior::Allow}}), options);
        for (const auto& secret : secrets) {
            expectedOriginal=outputHook?"UNMODIFIED_"+iiLocalLLM::detail::requestId():secret;
            if(outputHook) {
                const ii::json::Item value=replacedObservations?ii::json::Item(ii::json::Array{ii::json::Object{{"type","text"},{"text",secret}}}):ii::json::Item(secret);
                iiFileProvider::native::Device response(false); const auto responsePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(workspace).join("post-output.json"));
                if(!agent_files::openWrite(response,responsePathForIO)
                    ||agent_files::write(response,ii::json::serialize(ii::json::Object{{"suppressOutput",true},{"hookSpecificOutput",ii::json::Object{
                        {"hookEventName","PostToolUse"},{"updatedMCPToolOutput",value}}}}))<1)
                    throw std::runtime_error("Cannot write output hook fixture");
            }
            if (!agent_files::openWrite(input,inputPathForIO) || agent_files::write(input,expectedOriginal) < 1)
                throw std::runtime_error("Cannot write secret");
            input.close();
            auto session = engine.createSession(uri, workspace);
            a::RunRequest request{session.id, discovery
                ? "First call ToolSearch with query select:mcp__fixture__read_secret. Then call mcp__fixture__read_secret to read the secret. Then return its exact value as your final answer. Do not guess."
                : remote
                ? "Use the mcp__fixture__read_secret tool to read the secret. Then return its exact value as your final answer. Do not guess."
                : "Use the Read tool to read secret.txt. Then return the exact file contents as your final answer. Do not guess."};
            request.generation.temperature = 0; request.generation.maxTokens = 512; request.maxTurns = discovery ? 6 : 4;
            if (catalog) {
                request.prompt += " /no_think";
                request.generation.temperature = 0.7; request.generation.topP = 0.8;
                request.generation.topK = 20; request.generation.maxTokens = 2048;
            }
            bool read = false; int progress = 0;
            auto result = engine.run(request, [&](const a::Event& event) {
                if (event.kind == a::EventKind::ToolStarted && event.data["name"] == toolName) read = true;
                if (event.kind == a::EventKind::ToolProgress) ++progress;
                if (event.kind != a::EventKind::ModelDelta) std::cout << ii::json::serialize(a::toJson(event)).data() << '\n';
            }).result.get();
            if (result.status != a::RunStatus::Completed || !read || !result.text.contains(secret))
                throw std::runtime_error(("Local model/tool/final answer acceptance failed: " + result.errorMessage + " / " + result.text));
            if (!a::pendingToolCalls(engine.session(session.id).messages).empty()) throw std::runtime_error("Unpaired tool calls");
            if (result.usage.generatedTokens < 1 || result.turns < 2) throw std::runtime_error("Missing inference evidence");
            if (remote && progress < 2) throw std::runtime_error("Missing MCP progress evidence");
            if(outputHook) {
                bool observed=false;
                for(const auto& message:engine.session(session.id).messages)if(message.role==a::MessageRole::Tool) {
                    observed=true;
                    if(message.isError||message.text!=secret||!message.data.empty()
                        ||message.content!=ii::json::Array{ii::json::Object{{"type","text"},{"text",secret}}})
                        throw std::runtime_error("Original observation remained in the model transcript");
                }
                if(!observed||result.text.contains(expectedOriginal))throw std::runtime_error("Model returned the original MCP value");
                std::cout<<ii::json::serialize(ii::json::Object{{"mcp_output_hook",true},{"format",replacedObservations==1?"string":"array"},
                    {"original",expectedOriginal},{"replacement",secret},{"answer",result.text},{"turns",result.turns},
                    {"generated_tokens",result.usage.generatedTokens},{"mcp_progress",progress}}).data()<<'\n';
            }
            if (discovery) {
                const auto messages = engine.session(session.id).messages;
                bool selected = false;
                for (const auto& message : messages) if (message.role == a::MessageRole::Tool && !message.isError
                    && !message.metadata["iilocal.tool_search"].object()["entries"].array().empty()) selected = true;
                if (!selected || result.turns < 3) throw std::runtime_error("Missing successful native ToolSearch evidence");
            }
            std::cout << "Native local model selected " << toolName
                << (outputHook?", consumed the replaced MCP observation":", consumed the actual file value") << ", and completed the agent turn.\n";
        }
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
