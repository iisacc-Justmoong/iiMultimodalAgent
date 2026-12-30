# iiMultimodalAgent

**Version 0.1.3** combines the persistent agent engine and iiSDKCore runtime
mount in one C++23 module. Use `Engine::run` for a regular turn or
`Engine::runMounted` for a turn with a host-selected runtime, application and
plugin slots. The same conversation, model, permission policy, tool execution
and hooks handle both calls. Only explicit host grants enable native actions.

The [runtime guide](docs/RuntimeMount.md) covers the Core event loop,
process-first observation, actions, multimodal inputs, Python and compatibility
imports. See the [host example](example/host/src/HostTests.cpp) for a command
bound to an application object, and the [verification report](docs/RuntimeVerification.md)
for platform coverage. Native desktop providers use process identity and the
OS accessibility API. They never capture the display. The new MCP, skill and
instruction mount types are contracts only. Existing configured integrations
remain available through the original agent APIs.

Native evidence-based failure reports are available through
`iiMultimodalAgent::FailureDiagnostics` without Qt in the reporting code.
See [Failure diagnostics](docs/FailureDiagnostics.md) for evidence limits and
integration with the agent engine and local model explanations.

The opt-in local RAG component indexes host-selected creator and project text,
retains source revisions and byte-level citations, and connects retrieval to
the existing model and permission-controlled agent tool interfaces. It does not
automatically scan private files or infer images from captions. See
[Local retrieval and generation](docs/Rag.md) for access controls, CLI usage,
the optional iiDecision evidence gate, and retrieval and citation limitations.
Embedding-based semantic and hybrid retrieval use a replaceable provider and a
model-fingerprinted local vector cache; iiLocalLLM 0.56.1 supplies native GGUF
text embeddings through its service interface.

The built-in `find-iso` skill finds publisher-provided operating system ISO
media and reports the evidence for architecture, licensing and verification.
Engines expose it automatically when their built-in web fetcher is enabled or
the host registers `WebSearch` or `WebFetch` before creating the engine.
Hosts retain control over the tools and their permissions; actual retrieval
depends on the provider. See [Skills](docs/Skills.md).

C++23 multimodal agent orchestration, extracted from iiLocalLLM 0.55.1.
The package first shipped as 0.1.0. It owns the agent harness, session
persistence, tools, permissions, hooks, memory, background work, subagents, teams,
MCP client/server, authenticated API, and iiDecision admission/model routing.
Host-configured GraphQL endpoints are available to the agent, direct API clients,
the CLI and MCP through the same permission-controlled tool. See [agent API](docs/AgentAPI.md).

- `iiMultimodalAgent` owns the agent lifecycle, tool and model orchestration, media delivery and decision integration.
- `iiSDKCore` 0.20 supplies the runtime, event loop, monitoring and native plugin ABI.
- `iiNetwork` 0.6 supplies the GraphQL transport and depends on iiJson.
- Module: iiLocalLLM 0.56.1; Responsibility: Model management, text embeddings, and text/image/audio/timestamped-frame understanding through supported models
- Module: iiDecision 0.0.5; Responsibility: Independent decision library; the agent owns host economics and admission/routing policy
- Module: iiLocalDiffusion 0.6; Responsibility: In-process native image generation
- Module: iiAudioGen 0.3; Responsibility: Host-selected audio generation backend and float32 PCM
- Module: iiVoiceOver 0.2; Responsibility: In-process Piper/ONNX speech synthesis
- Module: iiFileProvider / Native 0.8.2; Responsibility: Exclusive file publication, metadata and preview pipeline

The agent links the eight SDK modules listed above.
Neither iiLocalLLM nor iiDecision depends on the agent. Models and destinations
are host configuration, never arbitrary model tool arguments. No model download
or runtime installation occurs implicitly.

The native image adapter is an internal shared library beside the agent library.
It loads on the first actual native image call, after ordinary tool admission;
starting a text agent does not load the image/tensor backend. It uses the same
C++23 tool API and adds no interpreter. Install the complete package, including
`iiMultimodalAgentImages`, rather than copying the main library alone. Hosts that
call iiLocalDiffusion functions directly additionally link that SDK's target.
The installed `iiMultimodalAgent::NativeImages` imported target exposes the
adapter's runtime file to native bundle deployers. Applications link the main
`iiMultimodalAgent::iiMultimodalAgent` target; the adapter remains loaded on demand.

The inherited harness uses Qt 6.8.3 Core/Network; this extraction is not a Qt-free
rewrite. The adapters add no QtGui dependency. iiAudioGen's existing Diffusers
backend runs a Python worker; binding it does not make it native in-process
inference. Hosts can inject an `iiAudioGen::Backend` without changing the agent.

The native LVUI agent-question view and its iiSDKCore-backed C++ presentation
model are described in [Native question view](docs/NativeQuestionView.md).
The previous Qt Quick view remains isolated as legacy for existing Qt hosts;
installing the new view does not by itself migrate those applications.

## Build, install and link

Install the SDK dependencies and iiSDKBuilder first. Use the Qt 6.8.3 Core
and Network prefixes from the same kit. The installer accepts `IISDK_ROOT`,
`IISDK_BUILDER`, `QT_PREFIX_PATH`, `CMAKE_PREFIX_PATH`, `PYTHON`,
`PYBIND11_PREFIX` and `BUILD_JOBS`. Native bindings require the selected
interpreter's development headers and pybind11 3.

```sh
IIMULTIMODALAGENT_ISOLATED=ON INSTALL_PREFIX="$PWD/build/install" \
  QT_PREFIX_PATH="/path/to/Qt/6.8.3/kit" ./install.sh
```

A fresh build uses an isolated iiSDKBuilder kit in `build/merged`. The SDK-wide
installer can supply an existing Release cache in `build/`. The script verifies
the offline suite, stages the package and tests C, C++ and Python consumers.
Set `IIMULTIMODALAGENT_BUILD_PYTHON=OFF` for a build without the native Python
extension. Direct CMake configuration leaves that binding off by default. Model
qualification uses explicit `IIMULTIMODALAGENT_TEST_*` paths in a separate kit.

Use the installed agent prefix and the same dependency prefixes in the host.
The compatibility config for `iiAgentHarness` aliases the target below.
Replace stale package paths and rebuild previous consumers. The Python
extension and the forwarding import live together in `lib/iiMultimodalAgent/python`.
The previous native harness license and the binding license are preserved under
`resources/agent/licenses/`.

```cmake
find_package(iiMultimodalAgent 0.1.3 CONFIG REQUIRED)
target_link_libraries(MyApp PRIVATE iiMultimodalAgent::iiMultimodalAgent)
```

```cpp
#include <iiMultimodalAgent>
namespace agent = iiMultimodalAgent::agent;

agent::EngineOptions options;
options.sessionsDirectory = "/private/agent/sessions";
options.multimodal.outputDirectory = "/existing/generated/files";
options.multimodal.image = iiLocalDiffusion::NativeGenerationRequest{};
options.multimodal.image->modelPath = "/models/image-model.iildmodel";
options.multimodal.image->width = options.multimodal.image->height = options.multimodal.image->steps = 0; // Use backend defaults.
options.multimodal.imageModels["moss"] = "/models/moss-image"; // Optional host-approved ID.
options.multimodal.audio = hostLoadedAudioGenerator;
options.multimodal.speech = hostSpeechSynthesizer;
options.decision.valueUnit = "USD"; // Same unit as the trusted host estimates.
// Set trusted decision profiles/inputs and the host permission policy.
agent::Engine engine(hostModel, hostToolRegistry, hostPermissionPolicy, options);
```

Configured providers register `GenerateImage`, `GenerateAudio` and `Speak`.
`ServiceModel` adapts an existing iiLocalLLM `Service` to the agent `Model` interface;
hosts can also implement `Model` directly. `Api` gives each authenticated client
a private generated-media directory. Direct MCP hosts may add
`multimodalTools(services)` to their registry.
`GenerateImage` selects host-approved model IDs, preserves explicit parameters,
and leaves unspecified dimensions and steps to the image backend. The result and
PNG record reported applied settings; legacy custom executors that do not report
their settings are identified as unreported. Model support remains the selected
executor's responsibility.

Default iiDecision policy defers work without trusted probability/value/cost
assessments. Permissions remain a separate requirement. Supply host profiles or
authenticated decision procedures; never invent economic estimates in model output.

Entrypoints are `iiMultimodalAgentD`, `iimagent-service`, `iimagent`, `iimagent-mcp`
(supported Unix hosts), and `iimagent-plugins`. Existing wire methods and persisted
schemas stay stable. Inference-only `iiLocalLLMD` and `iillm` remain in iiLocalLLM.
See [Migration](docs/Migration.md), [Multimodal services](docs/MultimodalServices.md),
[DecisionGate](docs/DecisionGate.md), [Agent harness](docs/AgentHarness.md), and
[Verification](docs/Verification.md).

Related implementation contracts: [Native tool turns](docs/NativeToolTurns.md), [Context admission](docs/ContextAdmission.md).

See [MCP startup and lightweight IPC client](docs/McpPeerStartup.md) for managed dependency preparation and client runtime boundaries.

Source files and adjacent headers are organized by responsibility under `src/`; the installed `iiMultimodalAgent/...` include paths remain stable. See [source layout](docs/SourceLayout.md).

Compilation outputs stay in `build/`; third-party source trees are reused from `resources/dependencies/`. Test outputs use a disposable directory under `resources/.state/` and are cleaned after CTest. See [build layout](docs/BuildLayout.md).

<!-- workspace-docs:readme:start -->
## Documentation entry points

- Human overview: this English `README.md`.
- Agent instructions: [AGENT.md](AGENT.md).
- Human documentation: [documentation index](docs/README.md).
- Structured agent documentation: [agent index](docs/agent-index.json).
<!-- workspace-docs:readme:end -->

---
수정: Codex (GPT-6) · 2026-12-30 16:40 KST · 통합 에이전트의 C++ 및 Python API와 iiSDKBuilder 설치·검증 절차 반영

## 작성·변경 기록

- 변경: Codex | 2026-12-30T16:40:32+09:00 | 통합 에이전트의 C++ 및 Python API와 iiSDKBuilder 설치·검증 절차 반영.
