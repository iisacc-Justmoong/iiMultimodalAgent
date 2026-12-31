#include "NativeFixture.h"
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <cstdint>
#include <filesystem>
#include "../tools/MultimodalConfig.h"
#include <iiFileProviderNative.h>
#include <iiFileProviderPresentation.h>
#include "CTestSupport.h"

namespace {
struct PresentationCleanup {
    std::filesystem::path root;
    ~PresentationCleanup() { try { iiFileProvider::native::Presentation::cancelPending(root); } catch (...) {} }
};
}

class MultimodalConfigTests final {
public:
    void hostConfigIsPrivateOutsideTheWorkspaceAndRejectsUnknownFields() {
        agent_ctest::Workspace root;PresentationCleanup cleanup{iiFileProvider::fsio::path(root.path())};
        const auto workspace=root.join("work");iiFileProvider::fsio::ensureDirectory(workspace);
        auto write=[&](std::string path,std::string_view bytes){iiFileProvider::native::File::create(iiFileProvider::fsio::path(path),bytes);iiFileProvider::fsio::setMode(path,std::filesystem::perms::owner_read|std::filesystem::perms::owner_write);};
        const auto path=root.join("multimodal.json");write(path,"{}");
        CTEST_CHECK(iiLocalLLMClient::multimodalConfig(path,workspace).image==std::nullopt);
        const auto inside=root.join("work/inside.json");write(inside,"{}");
        CTEST_THROWS(iiLocalLLM::Error,iiLocalLLMClient::multimodalConfig(inside,workspace));
        const auto invalid=root.join("invalid.json");write(invalid,"{\"output\":\"/arbitrary/path\"}");
        CTEST_THROWS(iiLocalLLM::Error,iiLocalLLMClient::multimodalConfig(invalid,workspace));
    }
    void imageBindsAnExistingHostPathAndAudioRequiresExplicitRuntime() {
        agent_ctest::Workspace root;PresentationCleanup cleanup{iiFileProvider::fsio::path(root.path())};iiFileProvider::fsio::ensureDirectory(root.join("work"));
        const auto model=root.join("test.gguf");iiFileProvider::native::File::create(iiFileProvider::fsio::path(model),"fixture");
        const auto config=root.join("host.json");
        const auto bytes=ii::json::serialize(ii::json::Object{{"image",ii::json::Object{{"model",model}}}});
        iiFileProvider::native::File::create(iiFileProvider::fsio::path(config),std::string_view(bytes.data(),std::size_t(bytes.size())));
        iiFileProvider::fsio::setMode(config,std::filesystem::perms::owner_read|std::filesystem::perms::owner_write);
        const auto loaded=iiLocalLLMClient::multimodalConfig(config,root.join("work"));
        CTEST_CHECK(loaded.image);CTEST_COMPARE(loaded.image->modelPath,iiFileProvider::fsio::path(model));
        CTEST_COMPARE(loaded.image->width,0);CTEST_COMPARE(loaded.image->height,0);CTEST_COMPARE(loaded.image->steps,0);
        CTEST_COMPARE(loaded.image->seed,std::get<std::int64_t>(iiLocalDiffusion::ImageParameters::defaults().values.at("seed")));
        const auto invalid=root.join("audio.json");iiFileProvider::native::File::create(iiFileProvider::fsio::path(invalid),"{\"audio\":{\"model\":\"model\"}}");
        iiFileProvider::fsio::setMode(invalid,std::filesystem::perms::owner_read|std::filesystem::perms::owner_write);
        CTEST_THROWS(iiLocalLLM::Error,iiLocalLLMClient::multimodalConfig(invalid,root.join("work")));
    }
    void imageModelAliasesAreHostOwnedAndValidated() {
        agent_ctest::Workspace root;PresentationCleanup cleanup{iiFileProvider::fsio::path(root.path())};iiFileProvider::fsio::ensureDirectory(root.join("work"));
        const auto first=root.join("first.gguf"),second=root.join("second.gguf");
        iiFileProvider::native::File::create(iiFileProvider::fsio::path(first),"one");
        iiFileProvider::native::File::create(iiFileProvider::fsio::path(second),"two");
        auto load=[&](const std::string& name,const ii::json::Object& image) {
            const auto config=root.join(name);const auto bytes=ii::json::serialize(ii::json::Object{{"image",image}});
            iiFileProvider::native::File::create(iiFileProvider::fsio::path(config),
                std::string_view(bytes.data(),std::size_t(bytes.size())));
            iiFileProvider::fsio::setMode(config,std::filesystem::perms::owner_read|std::filesystem::perms::owner_write);
            return iiLocalLLMClient::multimodalConfig(config,root.join("work"));
        };
        const auto loaded=load("models.json",{{"model",first},{"models",ii::json::Object{{"fast",second}}}});
        CTEST_COMPARE(loaded.imageModels.at("fast"),iiFileProvider::fsio::path(second));
        CTEST_THROWS(iiLocalLLM::Error,load("bad.json",{{"model",first},{"models",ii::json::Object{{"../bad",second}}}}));
        CTEST_THROWS(iiLocalLLM::Error,load("reserved.json",{{"model",first},{"models",ii::json::Object{{"default",second}}}}));
        CTEST_THROWS(iiLocalLLM::Error,load("wrong-type.json",{{"model",first},{"models",ii::json::Array{second}}}));
        CTEST_THROWS(iiLocalLLM::Error,load("missing.json",{{"model",first},{"models",ii::json::Object{{"fast",root.join("missing")}}}}));
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    MultimodalConfigTests tests;
    runner.run("hostConfigIsPrivateOutsideTheWorkspaceAndRejectsUnknownFields", [&] { tests.hostConfigIsPrivateOutsideTheWorkspaceAndRejectsUnknownFields(); });
    runner.run("imageBindsAnExistingHostPathAndAudioRequiresExplicitRuntime", [&] { tests.imageBindsAnExistingHostPathAndAudioRequiresExplicitRuntime(); });
    runner.run("imageModelAliasesAreHostOwnedAndValidated", [&] { tests.imageModelAliasesAreHostOwnedAndValidated(); });
    return runner.result();
}
