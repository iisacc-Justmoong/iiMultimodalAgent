#include <algorithm>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <AgentFiles.h>
#include "native_link.h"
#include "CTestSupport.h"
#include "iiMultimodalAgent/agent/ProjectContext.h"
#include "iiMultimodalAgent/agent/Engine.h"
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a = iiMultimodalAgent::agent;
namespace {
void put(const std::string& path, const std::string& value) {
    if (!iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent())) throw std::runtime_error("mkdir failed");
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path); if (!agent_files::openWrite(file,filePathForIO) || agent_files::write(file,value) != value.size()) throw std::runtime_error("write failed");
}
std::vector<std::string> names(const a::ProjectContext& context) {
    std::vector<std::string> result; for (const auto& file : context.files) result.push_back(iiFileProvider::fsio::PathInfo(file.path).name()); return result;
}
class ObservingModel final : public a::Model {
public:
    std::vector<a::ModelRequest> requests;
    std::string changedFile;
    a::ModelReply generate(const a::ModelRequest& request, const CancellationToken& token, const TextCallback&) override {
        token.throwIfCancelled(); requests.push_back(request);
        if (requests.size() == 1) {
            put(changedFile, "Changed root instructions");
            return {{}, {{"read-source", "Read", {{"path", "src/code.cpp"}}}}};
        }
        return {"done", {}};
    }
};
}
class ContextTests {
public:
    void utf8BomAndWindowsNewlinesKeepRuleScope() {
        agent_ctest::Workspace dir;
        const auto bytes = ii::core::decode_hex("efbbbf").value() + std::string("---\r\npaths: 'src/*.cpp'\r\n---\r\n한국어 규칙 @../../지침.md\r\n");
        put(dir.join(".claude/rules/windows.md"), bytes);
        put(dir.join(std::string("지침.md")), std::string("추가 지침"));
        CTEST_CHECK(a::loadProjectContext(dir.path()).files.empty());
        const auto context = a::loadProjectContext(dir.path(), {"src/code.cpp"});
        CTEST_COMPARE(context.files.size(), 2);
        CTEST_CHECK(context.message().text.contains("추가 지침"));
        CTEST_COMPARE(context.files.front().sha256, std::string(iiFileProvider::native::sha256(bytes)));
        CTEST_CHECK(context.files.front().transformed);
    }
    void markdownBoundariesAndEscapedPaths() {
        agent_ctest::Workspace dir;
        put(dir.join("CLAUDE.md"), "# Heading @./heading.md\n\n- List @./space\\ name.md#section\n\n<!-- hidden @./hidden.md --> @./residue.md\n\nInline <!-- keep this --> comment.\n\n    @./code.md\n\n<!-- unclosed @./hidden.md\n");
        for (const auto& name : {"heading.md", "space name.md", "hidden.md", "residue.md", "code.md"}) put(dir.join(name), name);
        const auto context = a::loadProjectContext(dir.path());
        CTEST_COMPARE(names(context), (std::vector<std::string>{"CLAUDE.md", "heading.md", "space name.md", "residue.md"}));
        CTEST_CHECK(context.files.front().content.contains("Inline <!-- keep this --> comment."));
        CTEST_CHECK(context.files.front().content.contains("<!-- unclosed"));
        CTEST_CHECK(!context.files.front().content.contains("<!-- hidden"));
        CTEST_CHECK(context.files.front().content.contains("    @./code.md"));
    }
    void excludesCyclesAndResourceLimits() {
        agent_ctest::Workspace dir;
        put(dir.join("CLAUDE.md"), "@./one.md\n@./two.md");
        put(dir.join("one.md"), "one @./CLAUDE.md"); put(dir.join("two.md"), "two");
        a::ProjectContextOptions options; options.excludes = {"two.md"};
        CTEST_COMPARE(names(a::loadProjectContext(dir.path(), {}, options)), (std::vector<std::string>{"CLAUDE.md", "one.md"}));
        options.maxFiles = 1;
        CTEST_THROWS(Error, a::loadProjectContext(dir.path(), {}, options));
        options = {}; options.maxImportDepth = 1;
        CTEST_THROWS(Error, a::loadProjectContext(dir.path(), {}, options));
        options = {}; options.maxTotalBytes = 25;
        CTEST_THROWS(Error, a::loadProjectContext(dir.path(), {}, options));
        put(dir.join("CLAUDE.md"), "Root");
        put(dir.join(".claude/rules/a.md"), "A"); put(dir.join(".claude/rules/b.md"), "B");
        options = {}; options.maxScannedEntries = 1;
        CTEST_THROWS(Error, a::loadProjectContext(dir.path(), {}, options));
        put(dir.join(".claude/rules/a.md"), "---\npaths: '{a,b}{a,b}{a,b}{a,b}{a,b}{a,b}{a,b}{a,b}'\n---\nA");
        CTEST_THROWS(Error, a::loadProjectContext(dir.path()));
    }
    void internalSymlinkDedupAndInvalidRunDoesNotPersist() {
        agent_ctest::Workspace dir;
        put(dir.join("CLAUDE.md"), "@./alias.md\n@./import.md"); put(dir.join("import.md"), "Shared");
        CTEST_CHECK(createNativeTestLink(dir.join("import.md"), dir.join("alias.md")));
        CTEST_COMPARE(names(a::loadProjectContext(dir.path())), (std::vector<std::string>{"CLAUDE.md", "import.md"}));
        auto model = std::make_shared<ObservingModel>(); auto registry = std::make_shared<a::ToolRegistry>();
        a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = dir.join("sessions");
        a::Engine engine(model, registry, std::make_shared<a::RulePolicy>(), options);
        const auto session = engine.createSession("fixture", dir.path());
        a::RunRequest request{session.id, "bad context"}; request.contextPaths = {"../outside"};
        CTEST_COMPARE(engine.run(request).result.get().status, a::RunStatus::Failed);
        CTEST_CHECK(engine.session(session.id).messages.empty()); CTEST_CHECK(model->requests.empty());
        a::SessionStore store(options.sessionsDirectory);
        { auto lease = store.acquire(session.id); a::Message message{{}, a::MessageRole::User, "scoped input"};
          message.metadata = {{"iilocal.context_paths", ii::json::Array{"sub/new.cpp"}}}; lease->append(message); }
        put(dir.join("sub/AGENTS.md"), "Persisted nested scope");
        CTEST_CHECK(engine.context(session.id).message().text.contains("Persisted nested scope"));
        const auto fork = engine.forkSession(session.id);
        CTEST_CHECK(engine.context(fork.id).message().text.contains("Persisted nested scope"));
    }
    void engineLoadsAndRefreshesRealToolContext() {
        agent_ctest::Workspace dir;
        put(dir.join("AGENTS.md"), "Original root instructions");
        put(dir.join("src/AGENTS.md"), "Nested source instructions");
        put(dir.join("src/code.cpp"), "observed source");
        auto model = std::make_shared<ObservingModel>(); model->changedFile = dir.join("AGENTS.md");
        auto registry = std::make_shared<a::ToolRegistry>(); a::registerWorkspaceTools(*registry, dir.path());
        auto policy = std::make_shared<a::RulePolicy>();
        a::EngineOptions options{.decision={.enabled=false}}; options.sessionsDirectory = dir.join("sessions");
        a::Engine engine(model, registry, policy, options);
        const auto session = engine.createSession("fixture", dir.path(), "Host policy");
        const auto run = engine.run({session.id, "Read the source"}).result.get();
        CTEST_CHECK_MESSAGE(run.status == a::RunStatus::Completed, (run.errorMessage).c_str());
        CTEST_COMPARE(model->requests.size(), 2);
        CTEST_COMPARE(model->requests[0].systemPrompt, "Host policy");
        CTEST_CHECK(model->requests[0].messages.front().text.contains("Original root instructions"));
        CTEST_CHECK(!model->requests[0].messages.front().text.contains("Nested source instructions"));
        CTEST_CHECK(model->requests[1].messages.front().text.contains("Changed root instructions"));
        CTEST_CHECK(!model->requests[1].messages.front().text.contains("Original root instructions"));
        CTEST_CHECK(model->requests[1].messages.front().text.contains("Nested source instructions"));
        const auto restored = engine.session(session.id);
        CTEST_COMPARE(restored.messages.size(), 4);
        CTEST_CHECK(!restored.messages.front().metadata.contains("iilocal.project_context"));
        CTEST_CHECK(std::ranges::contains(a::projectContextPaths(restored.messages), dir.join("src/code.cpp")));
        a::ToolRunner runner(registry, std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        a::ToolContext context; context.sessionId = session.id; context.workingDirectory = dir.path(); context.artifactsDirectory = dir.join("artifacts");
        CTEST_CHECK(runner.run({"edit", "Edit", {{"path", "AGENTS.md"}, {"old_string", "Changed"}, {"new_string", "Replaced"}}}, context).isError);
    }
    void deleteRequiresAnUnchangedReadAndPermission() {
        agent_ctest::Workspace dir;put(dir.join("item.txt"),"first");
        auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,dir.path());
        a::ToolContext context;context.sessionId="delete-test";context.workingDirectory=dir.path();
        a::ToolRunner denied(registry,std::make_shared<a::RulePolicy>());
        a::ToolRunner allowed(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        CTEST_CHECK(denied.run({"d","Delete",{{"path","item.txt"}}},context).isError);
        CTEST_CHECK(allowed.run({"d","Delete",{{"path","item.txt"}}},context).isError);
        CTEST_CHECK(!allowed.run({"r","Read",{{"path","item.txt"}}},context).isError);
        put(dir.join("item.txt"),"changed");
        CTEST_CHECK(allowed.run({"d","Delete",{{"path","item.txt"}}},context).isError);
        CTEST_CHECK(!allowed.run({"r","Read",{{"path","item.txt"}}},context).isError);
        CTEST_CHECK(!allowed.run({"d","Delete",{{"path","item.txt"}}},context).isError);
        CTEST_CHECK(!agent_ctest::exists(dir.join("item.txt")));
    }
    void orderImportsAndMarkdown() {
        agent_ctest::Workspace dir;
        put(dir.join("CLAUDE.md"), "Root @./import.md\n\n<!-- private note -->\n\n`@./inline.md`\n\n```text\n@./code.md\n```\n");
        put(dir.join("import.md"), "Imported @./CLAUDE.md\n");
        put(dir.join("inline.md"), "MUST NOT IMPORT INLINE");
        put(dir.join("code.md"), "MUST NOT IMPORT CODE");
        put(dir.join(".claude/CLAUDE.md"), "Dot instructions");
        put(dir.join(".claude/rules/z.md"), "Z");
        put(dir.join(".claude/rules/sub/a.md"), "A");
        put(dir.join("CLAUDE.local.md"), "Local");
        put(dir.join("AGENTS.md"), "Agent instructions");
        const auto snapshot = a::loadProjectContext(dir.path());
        CTEST_COMPARE(names(snapshot), (std::vector<std::string>{"CLAUDE.md", "import.md", "CLAUDE.md", "a.md", "z.md", "CLAUDE.local.md", "AGENTS.md"}));
        CTEST_CHECK(!snapshot.files.front().content.contains("private note"));
        CTEST_CHECK(snapshot.files.front().content.contains("`@./inline.md`"));
        CTEST_CHECK(snapshot.files.front().content.contains("@./code.md"));
        CTEST_COMPARE(snapshot.files[1].parent, snapshot.files[0].path);
        CTEST_CHECK(snapshot.files.front().transformed);
        CTEST_CHECK(!snapshot.files[1].transformed);
        CTEST_COMPARE(snapshot.message().role, a::MessageRole::User);
        CTEST_CHECK(!snapshot.toJson(false).field("files").array().front().object().contains("content"));
        CTEST_CHECK(snapshot.message().text.contains("Agent instructions"));
    }
    void scopedRulesAndNestedDirectories() {
        agent_ctest::Workspace dir;
        put(dir.join("AGENTS.md"), "Root");
        put(dir.join("src/AGENTS.md"), "Source only");
        put(dir.join("other/AGENTS.md"), "Unrelated");
        put(dir.join(".claude/rules/cpp.md"), "---\npaths: [\"src/**/*.{cpp,h}\", \"!src/generated/**\"]\n---\nC++ rules\n");
        put(dir.join(".claude/rules/global.md"), "---\npaths: '**'\n---\nGlobal\n");
        put(dir.join("src/.claude/rules/header.md"), "---\npaths:\n  - '*.h'\n---\nHeaders\n");
        CTEST_COMPARE(names(a::loadProjectContext(dir.path())), (std::vector<std::string>{"global.md", "AGENTS.md"}));
        const auto cpp = a::loadProjectContext(dir.path(), {"src/a.cpp"});
        CTEST_CHECK(std::ranges::contains(names(cpp), "cpp.md")); CTEST_CHECK(!std::ranges::contains(names(cpp), "header.md"));
        CTEST_CHECK(cpp.message().text.contains("Source only")); CTEST_CHECK(!cpp.message().text.contains("Unrelated"));
        CTEST_CHECK(a::loadProjectContext(dir.path(), {"src/deep/a.h"}).message().text.contains("Headers"));
        CTEST_CHECK(!std::ranges::contains(names(a::loadProjectContext(dir.path(), {"src/generated/a.cpp"})), "cpp.md"));
        put(dir.join(".claude/rules/cpp.md"), "---\npaths: 'src/**/*.cpp'\n---\n@../../cpp-style.md");
        put(dir.join("cpp-style.md"), "Imported C++ style");
        const auto imported = a::loadProjectContext(dir.path(), {"src/a.cpp"});
        CTEST_CHECK(imported.message().text.contains("Imported C++ style"));
        for (const auto& file : imported.files) if (file.path.ends_with("cpp-style.md")) CTEST_COMPARE(file.patterns, (std::vector<std::string>{"src/**/*.cpp"}));
        CTEST_CHECK(!a::loadProjectContext(dir.path()).message().text.contains("Imported C++ style"));
        a::ProjectContextOptions options; options.rootDirectory = dir.path();
        const auto nested = a::loadProjectContext(dir.join("src"), {}, options);
        CTEST_CHECK(nested.message().text.contains("Root")); CTEST_CHECK(nested.message().text.contains("Source only"));
    }
    void refreshAndBounds() {
        agent_ctest::Workspace dir; put(dir.join("AGENTS.md"), "Version one");
        auto first = a::loadProjectContext(dir.path());
        CTEST_COMPARE(a::loadProjectContext(dir.path()).fingerprint, first.fingerprint);
        put(dir.join("AGENTS.md"), "Version two");
        auto second = a::loadProjectContext(dir.path());
        CTEST_CHECK(first.fingerprint != second.fingerprint);
        CTEST_COMPARE(second.files.front().sha256, std::string(iiFileProvider::native::sha256("Version two")));
        CTEST_CHECK(agent_ctest::remove(dir.join("AGENTS.md")));
        CTEST_CHECK(a::loadProjectContext(dir.path()).files.empty());
        a::ProjectContextOptions limits; limits.maxFileBytes = 8;
        put(dir.join("AGENTS.md"), "Too much content");
        CTEST_THROWS(Error, a::loadProjectContext(dir.path(), {}, limits));
        limits.enabled = false;
        CTEST_CHECK(a::loadProjectContext(dir.path(), {}, limits).files.empty());
        limits = {}; limits.maxTargetPaths = 1;
        CTEST_THROWS(Error, a::loadProjectContext(dir.path(), {"a", "b"}, limits));
        CancellationToken token; token.cancel();
        CTEST_THROWS(Error, a::loadProjectContext(dir.path(), {}, {}, token));
    }
    void confinementAndMalformedInput() {
        agent_ctest::Workspace dir; iiFileProvider::fsio::ensureDirectory(dir.join("workspace"));
        put(dir.join("outside.md"), "Outside");
        put(dir.join("workspace/CLAUDE.md"), "@../outside.md");
        CTEST_THROWS(Error, a::loadProjectContext(dir.join("workspace")));
        put(dir.join("workspace/CLAUDE.md"), "@./link.md");
        CTEST_CHECK(createNativeTestLink(dir.join("outside.md"), dir.join("workspace/link.md")));
        CTEST_THROWS(Error, a::loadProjectContext(dir.join("workspace")));
        put(dir.join("workspace/CLAUDE.md"), "Safe");
        CTEST_THROWS(Error, a::loadProjectContext(dir.join("workspace"), {"../outside.md"}));
        put(dir.join("workspace/.claude/rules/bad.md"), "---\npaths: {invalid: map}\n---\nInvalid rule");
        CTEST_THROWS(Error, a::loadProjectContext(dir.join("workspace")));
        put(dir.join("workspace/.claude/rules/bad.md"), "---\npaths: [*alias]\n---\nInvalid alias");
        CTEST_THROWS(Error, a::loadProjectContext(dir.join("workspace")));
        put(dir.join("workspace/.claude/rules/bad.md"), std::string("invalid\0bytes", 13));
        CTEST_THROWS(Error, a::loadProjectContext(dir.join("workspace")));
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    ContextTests tests;
    runner.run("utf8BomAndWindowsNewlinesKeepRuleScope", [&] { tests.utf8BomAndWindowsNewlinesKeepRuleScope(); });
    runner.run("markdownBoundariesAndEscapedPaths", [&] { tests.markdownBoundariesAndEscapedPaths(); });
    runner.run("excludesCyclesAndResourceLimits", [&] { tests.excludesCyclesAndResourceLimits(); });
    runner.run("internalSymlinkDedupAndInvalidRunDoesNotPersist", [&] { tests.internalSymlinkDedupAndInvalidRunDoesNotPersist(); });
    runner.run("engineLoadsAndRefreshesRealToolContext", [&] { tests.engineLoadsAndRefreshesRealToolContext(); });
    runner.run("deleteRequiresAnUnchangedReadAndPermission", [&] { tests.deleteRequiresAnUnchangedReadAndPermission(); });
    runner.run("orderImportsAndMarkdown", [&] { tests.orderImportsAndMarkdown(); });
    runner.run("scopedRulesAndNestedDirectories", [&] { tests.scopedRulesAndNestedDirectories(); });
    runner.run("refreshAndBounds", [&] { tests.refreshAndBounds(); });
    runner.run("confinementAndMalformedInput", [&] { tests.confinementAndMalformedInput(); });
    return runner.result();
}
