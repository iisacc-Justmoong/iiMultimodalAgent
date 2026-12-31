#include <zlib.h>
#include <algorithm>
#include "NativeFixture.h"
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <iiMultimodalAgent.h>
#include <iiFileProviderNative.h>
#include <iiFileProviderPresentation.h>
#include "CTestSupport.h"
#include <atomic>
#include <fstream>
#include <limits>

namespace a = iiMultimodalAgent::agent;
using iiLocalLLM::CancellationToken;
namespace {
class Audio final : public iiAudioGen::Backend {
public:
    std::atomic_int calls = 0;
    bool invalid = false;
    std::function<void()> during;
    iiAudioGen::GenerationOutcome generate(const iiAudioGen::GenerationRequest& request) override {
        ++calls;
        if (during) during();
        iiAudioGen::GenerationResult result;
        result.sampleRate = request.sampleRate; result.channels = request.channels;
        result.samples.assign(std::size_t(request.sampleRate * request.durationSeconds) * request.channels, 0.1F);
        if (invalid) result.samples.front() = std::numeric_limits<float>::infinity();
        return result;
    }
};
class Model final : public a::Model {
public:
    a::ModelReply generate(const a::ModelRequest& request, const CancellationToken&, const iiLocalLLM::TextCallback&) override {
        if (request.messages.back().role == a::MessageRole::Tool) {
            if (request.messages.back().content.empty()) throw std::runtime_error("Generated media did not reach the next model turn");
            return {"image received"};
        }
        return {{}, {{"image", "GenerateImage", {{"prompt", "a red square"}, {"width", 8}, {"height", 8}}}}};
    }
};
a::MultimodalServices services(const agent_ctest::Workspace& root, std::atomic_int& calls) {
    a::MultimodalServices result;
    result.outputDirectory = iiFileProvider::fsio::path(root.path());
    result.image = iiLocalDiffusion::NativeGenerationRequest{};
    result.image->modelPath = "host-owned-model.gguf";
    result.imageExecutor = [&calls](const auto& request, const auto& token, const auto& progress) {
        token.throwIfCancelled(); ++calls;
        if (progress) progress({iiLocalDiffusion::NativeGenerationStage::Denoising, 1, 1});
        iiLocalDiffusion::NativeGenerationResult image;
        image.width = request.width; image.height = request.height;
        image.rgb.assign(std::size_t(request.width) * request.height * 3, 127);
        return image;
    };
    return result;
}
a::ToolContext context(const agent_ctest::Workspace& root) {
    a::ToolContext result; result.sessionId="services-test"; result.runId="run"; result.workingDirectory=root.path();
    return result;
}
a::ToolContext context(const std::filesystem::path& root) {
    const auto utf8 = root.u8string();
    a::ToolContext result; result.sessionId="services-test"; result.runId="run";
    result.workingDirectory=std::string(reinterpret_cast<const char*>(utf8.data()), std::ptrdiff_t(utf8.size()));
    return result;
}
std::filesystem::path path(const std::string& value) { return iiFileProvider::fsio::path(value); }
struct PresentationCleanup {
    std::filesystem::path root;
    ~PresentationCleanup() { try { iiFileProvider::native::Presentation::cancelPending(root); } catch (...) {} }
};
void write(const std::string& name, const std::string& bytes) {
    iiFileProvider::native::File::create(path(name), std::string_view(bytes.data(), std::size_t(bytes.size())));
}
std::string json(const ii::json::Object& object) { return ii::json::serialize(object); }
void little(std::string& bytes, std::uint64_t value, int count) {
    for (int i=0;i<count;++i) bytes.push_back(char((value >> (8*i)) & 255));
}
std::string safetensors(const ii::json::Object& metadata, const ii::json::Object& assets = {}) {
    ii::json::Object header{{"__metadata__", metadata}};
    std::string payload;
    for (auto it=assets.begin();it!=assets.end();++it) {
        const auto bytes=json(it->second.object());
        const auto begin=payload.size(); payload+=bytes;
        header.set(it->first,ii::json::Object{{"dtype","U8"},{"shape",ii::json::Array{bytes.size()}},
            {"data_offsets",ii::json::Array{begin,payload.size()}}});
    }
    const auto body=json(header); std::string result; little(result,body.size(),8); result+=body; result+=payload; return result;
}
std::string gguf(const std::vector<std::pair<std::string,std::string>>& fields) {
    std::string result("GGUF");little(result,3,4);little(result,1,8);little(result,fields.size(),8);
    for(const auto& [key,value]:fields) {
        little(result,key.size(),8);result+=key;little(result,8,4);little(result,value.size(),8);result+=value;
    }
    return result;
}
std::string storedZip(const std::vector<std::pair<std::string,std::string>>& entries, bool zip64=false) {
    std::string result, directory;
    for (const auto& entry:entries) {
        const auto offset=result.size(); const auto& name=entry.first; const auto& data=entry.second;
        little(result,0x04034b50,4); little(result,20,2); little(result,0,2); little(result,0,2);
        little(result,0,4); little(result,0,4); little(result,data.size(),4); little(result,data.size(),4);
        little(result,name.size(),2); little(result,0,2); result+=name; result+=data;
        little(directory,0x02014b50,4); little(directory,zip64?45:20,2); little(directory,zip64?45:20,2); little(directory,0,2);
        little(directory,0,2); little(directory,0,4); little(directory,0,4);
        little(directory,zip64?0xffffffff:data.size(),4); little(directory,zip64?0xffffffff:data.size(),4); little(directory,name.size(),2);
        little(directory,zip64?28:0,2); little(directory,0,2); little(directory,0,2); little(directory,0,2);
        little(directory,0,4); little(directory,zip64?0xffffffff:offset,4); directory+=name;
        if(zip64) {little(directory,1,2);little(directory,24,2);little(directory,data.size(),8);
            little(directory,data.size(),8);little(directory,offset,8);}
    }
    const auto offset=result.size();result+=directory;
    if(zip64) {
        const auto zip64Offset=result.size();little(result,0x06064b50,4);little(result,44,8);
        little(result,45,2);little(result,45,2);little(result,0,4);little(result,0,4);
        little(result,entries.size(),8);little(result,entries.size(),8);little(result,directory.size(),8);little(result,offset,8);
        little(result,0x07064b50,4);little(result,0,4);little(result,zip64Offset,8);little(result,1,4);
    }
    little(result,0x06054b50,4);little(result,0,2);little(result,0,2);
    little(result,zip64?0xffff:entries.size(),2);little(result,zip64?0xffff:entries.size(),2);
    little(result,zip64?0xffffffff:directory.size(),4);little(result,zip64?0xffffffff:offset,4);
    little(result,0,2);return result;
}
}

class MultimodalServicesTests final {
public:
    void disabledServicesDoNotAdvertiseGeneration() {
        a::MultimodalServices empty;
        CTEST_CHECK(a::multimodalTools(empty).empty());
        CTEST_CHECK(!a::multimodalCapabilities(empty)["image_generation"].flag());
        CTEST_CHECK(!a::multimodalCapabilities(empty)["speech_synthesis"].flag());
    }
    void imageIsAValidPngAndProviderFileWithInlineMedia() {
        agent_ctest::Workspace root; PresentationCleanup cleanup{path(root.path())}; std::atomic_int calls=0;
        auto tools=a::multimodalTools(services(root,calls));
        CTEST_COMPARE(tools.size(),1);
        auto result=tools[0].execute({{"prompt","red square"},{"width",8},{"height",8}},context(root));
        CTEST_COMPARE(calls.load(),1); CTEST_CHECK(!result.isError);
        CTEST_COMPARE(result.data["provider"],"iiLocalDiffusion");
        const auto path=iiFileProvider::fsio::path(result.data["path"].text());
        const auto bytes=iiFileProvider::native::File::read(path,65536);
        const auto png=std::string(bytes.data(),std::ptrdiff_t(bytes.size()));
        CTEST_CHECK(png.size()>=41 && png.starts_with(ii::core::decode_hex("89504e470d0a1a0a").value()));
        CTEST_COMPARE(png.substr(12,4),std::string("IHDR"));
        const auto compressedLength=std::uint32_t(static_cast<unsigned char>(png[33]))*16777216U
            +std::uint32_t(static_cast<unsigned char>(png[34]))*65536U+std::uint32_t(static_cast<unsigned char>(png[35]))*256U
            +std::uint32_t(static_cast<unsigned char>(png[36]));
        CTEST_CHECK(compressedLength<=png.size()-41);
        std::string raw(200,'\0');
        uLongf count=raw.size();
        CTEST_COMPARE(uncompress(reinterpret_cast<Bytef*>(raw.data()),&count,
                                 reinterpret_cast<const Bytef*>(png.data()+41),compressedLength),Z_OK);
        raw.resize(count);
        CTEST_COMPARE(raw.size(),200);
        for(int row=0;row<8;++row) {
            CTEST_COMPARE(raw[row*25],char(0));
            for(int column=0;column<24;++column) CTEST_COMPARE(raw[row*25+1+column],char(127));
        }
        CTEST_CHECK(png.contains("iiSDK.Generation"));
        const auto settings=result.data["generation_settings"].object();
        CTEST_COMPARE(settings["report_status"],"unreported");
        CTEST_COMPARE(settings["output"].object()["width"],8);CTEST_COMPARE(settings["output"].object()["height"],8);
        const auto marker=png.find("iiSDK.Generation");
        CTEST_CHECK(marker>=8);CTEST_COMPARE(png.substr(marker-4,4),std::string("iTXt"));
        const auto length=(std::uint32_t(static_cast<unsigned char>(png[marker-8]))<<24)
            |(std::uint32_t(static_cast<unsigned char>(png[marker-7]))<<16)
            |(std::uint32_t(static_cast<unsigned char>(png[marker-6]))<<8)
            |std::uint32_t(static_cast<unsigned char>(png[marker-5]));
        const auto header=std::ptrdiff_t(std::string("iiSDK.Generation").size()+5);
        CTEST_COMPARE(ii::json::read_document(png.substr(marker+header,length-header)).value_or(ii::json::Item{}).object(),settings);
        CTEST_COMPARE(ii::core::decode_base64(result.content.front().object()["data"].text()),png);
    }
    void validationCancellationAndPermissionPreventSideEffects() {
        agent_ctest::Workspace root; std::atomic_int calls=0;
        auto registry=std::make_shared<a::ToolRegistry>();
        for(auto& tool:a::multimodalTools(services(root,calls)))registry->add(tool);
        a::ToolRunner runner(registry,std::make_shared<a::RulePolicy>());
        auto c=context(root);
        auto denied=runner.run({"denied","GenerateImage",{{"prompt","red"},{"width",8},{"height",8}}},c);
        CTEST_CHECK(denied.isError); CTEST_COMPARE(calls.load(),0);
        a::ToolRunner allowed(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        auto invalid=allowed.run({"invalid","GenerateImage",{{"prompt","red"},{"model_path","untrusted"}}},c);
        CTEST_CHECK(invalid.isError); CTEST_COMPARE(calls.load(),0);
        c.cancellation.cancel();
        CTEST_THROWS(iiLocalLLM::Error,allowed.run({"cancelled","GenerateImage",{{"prompt","red"}}},c));
        CTEST_COMPARE(calls.load(),0);
        CTEST_CHECK(iiFileProvider::fsio::PathInfo(root.path()).names({.kind=iiFileProvider::fsio::Listing::Kind::files}).empty());
    }
    void imageInputsAreNotRewrittenByHooksOrPermissionResponses() {
        agent_ctest::Workspace root;PresentationCleanup cleanup{path(root.path())};std::atomic_int calls=0;
        auto registry=std::make_shared<a::ToolRegistry>();
        for(auto& tool:a::multimodalTools(services(root,calls)))registry->add(tool);
        a::ToolRunnerOptions hooks;
        hooks.hooks.push_back([](const a::HookInput& input,const auto&) {
            a::HookResult result;
            if(input.kind==a::HookKind::BeforeTool) {
                auto edited=input.call.arguments;edited["steps"]=7;result.updatedArguments=edited;
            }
            return result;
        });
        const a::ToolCall call{"immutable","GenerateImage",{{"prompt","unchanged"},{"width",8},{"height",8},{"steps",50}}};
        auto result=a::ToolRunner(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),hooks).run(call,context(root));
        CTEST_CHECK(result.isError);CTEST_COMPARE(calls.load(),0);
        a::ToolRunnerOptions permission;
        permission.permissionResponse=[](const auto& input,const auto&,const auto&) {
            a::PermissionResponse response;response.behavior=a::PermissionBehavior::Allow;
            auto edited=input.arguments;edited["steps"]=9;response.updatedArguments=edited;return response;
        };
        result=a::ToolRunner(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Default),permission).run(call,context(root));
        CTEST_CHECK(result.isError);CTEST_COMPARE(calls.load(),0);
    }
    void imageSeedAndExplicitValuesReachTheExecutorWithoutNarrowing() {
        agent_ctest::Workspace root;PresentationCleanup cleanup{path(root.path())};std::atomic_int calls=0;auto config=services(root,calls);
        iiLocalDiffusion::NativeGenerationRequest observed;
        config.imageExecutor=[&](const auto& request,const auto&,const auto&) {
            observed=request;++calls;iiLocalDiffusion::NativeGenerationResult image;
            image.width=request.width;image.height=request.height;image.rgb.assign(std::size_t(image.width)*image.height*3,7);return image;
        };
        const auto tool=a::multimodalTools(config)[0];
        const auto result=tool.execute({{"prompt"," untouched "},{"width",8},{"height",8},{"steps",300},
            {"seed",std::int64_t(2147483648LL)}},context(root));
        CTEST_COMPARE(observed.prompt,std::string(" untouched "));CTEST_COMPARE(observed.steps,300);
        CTEST_COMPARE(observed.seed,std::int64_t(2147483648LL));CTEST_COMPARE(result.data["steps_source"],"request");
        tool.execute({{"prompt","x"},{"width",8},{"height",8},{"seed",-1}},context(root));
        CTEST_COMPARE(observed.seed,std::int64_t(-1));
        tool.execute({{"prompt","x"},{"width",8},{"height",8},{"seed",std::int64_t(std::numeric_limits<std::int64_t>::max())}},context(root));
        CTEST_COMPARE(observed.seed,std::numeric_limits<std::int64_t>::max());
        auto registry=std::make_shared<a::ToolRegistry>();registry->add(tool);
        a::ToolRunner runner(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        const auto admitted=runner.run({"wide-seed","GenerateImage",{{"prompt","x"},{"width",8},{"height",8},
            {"seed",std::int64_t(2147483648LL)}}},context(root));
        CTEST_CHECK(!admitted.isError);CTEST_COMPARE(observed.seed,std::int64_t(2147483648LL));
        const auto maximum=runner.run({"maximum-seed","GenerateImage",{{"prompt","x"},{"width",8},{"height",8},
            {"seed",std::int64_t(std::numeric_limits<std::int64_t>::max())}}},context(root));
        CTEST_CHECK(!maximum.isError);CTEST_COMPARE(observed.seed,std::numeric_limits<std::int64_t>::max());
    }
    void nativeAdapterRejectsMissingModelAndOversizeDefaultsBeforeInference() {
        agent_ctest::Workspace root;PresentationCleanup cleanup{path(root.path())};std::atomic_int calls=0;
        auto config=services(root,calls);config.imageExecutor={};
        config.image->modelPath=path(root.join("missing.safetensors"));
        config.image->width=0;config.image->height=0;config.image->steps=0;config.maximumImageDimension=64;
        auto tool=a::multimodalTools(config)[0];
        try { tool.execute({{"prompt","x"}},context(root));agent_ctest::fail(__FILE__, __LINE__, "Oversize backend defaults must fail"); }
        catch(const iiLocalLLM::Error& error) {
            CTEST_COMPARE(error.code(),iiLocalLLM::ErrorCode::RuntimeFailure);
            CTEST_CHECK(ii::core::ascii_lower(std::string(error.what())).contains(ii::core::ascii_lower("budget")));
        }
        config.maximumImageDimension=2048;tool=a::multimodalTools(config)[0];
        try { tool.execute({{"prompt","x"}},context(root));agent_ctest::fail(__FILE__, __LINE__, "A missing model must fail before inference"); }
        catch(const iiLocalLLM::Error& error) { CTEST_COMPARE(error.code(),iiLocalLLM::ErrorCode::RuntimeFailure); }
        CTEST_COMPARE(calls.load(),0);
    }
    void imageBackendResolvesOnlyUnspecifiedValuesAndReportsActualSettings() {
        agent_ctest::Workspace root;PresentationCleanup cleanup{path(root.path())};std::atomic_int calls=0;
        auto config=services(root,calls);config.imageExecutor={};
        config.image->width=0;config.image->height=0;config.image->steps=0;config.image->seed=-1;
        iiLocalDiffusion::NativeGenerationRequest observed;
        a::ReportingImageExecutor executor=[&](const auto& request,const auto&,const auto&) {
            observed=request;++calls;iiLocalDiffusion::NativeImageExecution execution;
            execution.report.resolvedRequest=request;
            auto& resolved=execution.report.resolvedRequest;
            if (!resolved.width) resolved.width=8;
            if (!resolved.height) resolved.height=8;
            if (!resolved.steps) resolved.steps=42;
            execution.image.width=resolved.width;execution.image.height=resolved.height;
            execution.image.rgb.assign(std::size_t(resolved.width)*resolved.height*3,3);
            iiLocalDiffusion::NativeImageStageSettings stage;stage.resolved=true;stage.seed=123456;
            stage.baseWidth=64;stage.baseHeight=64;stage.steps=resolved.steps;stage.hires=true;stage.hiresResolved=true;
            stage.hiresSteps=2;stage.hiresSchedulerSteps=8;stage.hiresSigmas={1.f,.5f,0.f};
            stage.samplerName="fixture";execution.report.stages.push_back(stage);return execution;
        };
        const auto tool=a::multimodalTools(config,executor)[0];
        const auto result=tool.execute({{"prompt","model default"}},context(root));
        CTEST_COMPARE(observed.width,0);CTEST_COMPARE(observed.height,0);CTEST_COMPARE(observed.steps,0);CTEST_COMPARE(observed.seed,std::int64_t(-1));
        const auto settings=result.data["generation_settings"].object();
        CTEST_COMPARE(settings["report_status"],"backend_reported");CTEST_COMPARE(settings["reported_by"],"host_executor");
        CTEST_COMPARE(settings["resolved_request"].object()["steps"],42);
        CTEST_COMPARE(settings["stages"].array().front().object()["seed"],123456);
        CTEST_COMPARE(settings["stages"].array().front().object()["hires_steps"],2);
        CTEST_COMPARE(settings["stages"].array().front().object()["hires_sigmas"].array().size(),3);
        CTEST_COMPARE(result.data["steps_source"],"backend_default");
        CTEST_THROWS(iiLocalLLM::Error,tool.execute({{"prompt","x"},{"steps",0}},context(root)));
        tool.execute({{"prompt","x"},{"steps",47},{"width",8}},context(root));
        CTEST_COMPARE(observed.steps,47);CTEST_COMPARE(observed.width,8);CTEST_COMPARE(observed.height,0);
    }
    void imageModelSelectionKeepsHostAndExplicitOptions() {
        agent_ctest::Workspace root;
        PresentationCleanup cleanup{path(root.path())};
        CTEST_CHECK(root.isValid());std::atomic_int calls=0;
        CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(root.join("model-a/transformer")));
        CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(root.join("MOSS-Image-not-a-model")));
        write(root.join("model-a/model_index.json"),json({{"_class_name","MOSSImagePipeline"}}));
        write(root.join("MOSS-Image-not-a-model/model_index.json"),json({{"_class_name","OtherPipeline"}}));
        std::error_code linkError;
        std::filesystem::create_symlink(path(root.join("model-a/model_index.json")),
            path(root.join("MOSS-Image-not-a-model/config.json")),linkError);
        auto config=services(root,calls);config.image->steps=27;
        config.imageModels={{"moss",path(root.join("model-a"))},
            {"renamed",path(root.join("MOSS-Image-not-a-model"))}};
        iiLocalDiffusion::NativeGenerationRequest observed;
        config.imageExecutor=[&](const auto& request,const auto&,const auto&) {
            ++calls;observed=request;iiLocalDiffusion::NativeGenerationResult result;
            result.width=request.width;result.height=request.height;result.rgb.assign(std::size_t(request.width)*request.height*3,1);return result;
        };
        auto tool=a::multimodalTools(config)[0];const auto c=context(root);
        const auto choices=tool.definition.inputSchema["properties"].object()["model"].object()["enum"].array();
        CTEST_CHECK(std::ranges::contains(choices, "default"));CTEST_CHECK(std::ranges::contains(choices, "moss"));CTEST_CHECK(std::ranges::contains(choices, "renamed"));
        auto result=tool.execute({{"prompt","x"},{"model","moss"},{"width",8},{"height",8}},c);
        CTEST_COMPARE(observed.modelPath,path(root.join("model-a")));CTEST_COMPARE(observed.steps,27);
        CTEST_COMPARE(result.data["steps"],27);CTEST_COMPARE(result.data["steps_source"],"host");
        const auto explicitResult=tool.execute({{"prompt","x"},{"model","moss"},{"width",8},{"height",8},{"steps",50}},c);
        CTEST_COMPARE(observed.steps,50);CTEST_COMPARE(explicitResult.data["steps_source"],"request");
        tool.execute({{"prompt","x"},{"model","renamed"},{"width",8},{"height",8}},c);
        CTEST_COMPARE(observed.steps,27);
        tool.execute({{"prompt","x"},{"width",8},{"height",8}},c);
        CTEST_COMPARE(observed.modelPath,config.image->modelPath);CTEST_COMPARE(observed.steps,27);
        auto defaultMoss=config;defaultMoss.image->modelPath=path(root.join("model-a"));
        a::multimodalTools(defaultMoss)[0].execute({{"prompt","x"},{"width",8},{"height",8}},c);
        CTEST_COMPARE(observed.steps,27);
        auto registry=std::make_shared<a::ToolRegistry>();registry->add(tool);
        a::ToolRunner runner(registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass));
        const auto admitted=runner.run({"alias","GenerateImage",{{"prompt","x"},{"model","moss"},{"width",8},{"height",8}}},c);
        CTEST_CHECK(!admitted.isError);CTEST_COMPARE(observed.steps,27);
        const auto rejected=runner.run({"unknown","GenerateImage",{{"prompt","x"},{"model","missing"}}},c);
        CTEST_CHECK(rejected.isError);
        const auto before=calls.load();
        CTEST_THROWS(iiLocalLLM::Error,tool.execute({{"prompt","x"},{"model","../model-a"}},c));
        CTEST_THROWS(iiLocalLLM::Error,tool.execute({{"prompt","x"},{"model",root.join("model-a")}},c));
        CTEST_THROWS(iiLocalLLM::Error,tool.execute({{"prompt","x"},{"model",true}},c));
        CTEST_COMPARE(calls.load(),before);
    }
    void embeddedMetadataDoesNotReplaceHostOptions() {
        agent_ctest::Workspace root;
        PresentationCleanup cleanup{path(root.path())};
        CTEST_CHECK(root.isValid());std::atomic_int calls=0;
        const auto model=root.join("opaque.safetensors");
        write(model,safetensors({},{{"__iild_assets__/other/model_index.json",ii::json::Object{{"_class_name","MOSSImagePipeline"}}},
            {"__iild_assets__/other/generation_config.json",ii::json::Object{{"num_inference_steps",12},{"width",16},{"height",24}}}}));
        auto config=services(root,calls);config.image->modelPath=path(model);config.maximumImageDimension=64;
        iiLocalDiffusion::NativeGenerationRequest observed;
        config.imageExecutor=[&](const auto& request,const auto&,const auto&) {++calls;observed=request;
            iiLocalDiffusion::NativeGenerationResult result;result.width=request.width;result.height=request.height;
            result.rgb.assign(std::size_t(request.width)*request.height*3,1);return result;};
        config.image->width=8;config.image->height=8;
        auto tool=a::multimodalTools(config)[0];
        auto result=tool.execute({{"prompt","x"}},context(root));
        CTEST_COMPARE(observed.steps,20);CTEST_COMPARE(observed.width,8);CTEST_COMPARE(observed.height,8);
        CTEST_COMPARE(result.data["steps_source"],"host");
        tool.execute({{"prompt","x"},{"steps",33},{"width",8}},context(root));
        CTEST_COMPARE(observed.steps,33);CTEST_COMPARE(observed.width,8);CTEST_COMPARE(observed.height,8);
    }
    void packagedModelsAreForwardedWithoutMetadataOverrides() {
        agent_ctest::Workspace root;
        PresentationCleanup cleanup{path(root.path())};
        CTEST_CHECK(root.isValid());std::atomic_int calls=0;
        const auto model=root.join("opaque.iildmodel");
        const auto zip64=root.join("opaque64.iildmodel"),duplicate=root.join("duplicate.iildmodel");
        const auto manifest=json({{"schema","iild-unified-model-v1"},{"stages",ii::json::Array{ii::json::Object{{"model","members/000/model.safetensors"}}}}});
        const std::vector<std::pair<std::string,std::string>> entries{{"model_index.json",manifest},
            {"members/000/model.safetensors",safetensors({{"modelspec.architecture","moss-image"}})}};
        write(model,storedZip(entries));write(zip64,storedZip(entries,true));
        write(duplicate,storedZip({entries[0],entries[0],entries[1]}));
        auto config=services(root,calls);config.image->modelPath=path(model);config.image->width=8;config.image->height=8;
        config.imageModels={{"zip64",path(zip64)},{"duplicate",path(duplicate)}};
        int steps=0;config.imageExecutor=[&](const auto& request,const auto&,const auto&) {++calls;steps=request.steps;
            iiLocalDiffusion::NativeGenerationResult result;result.width=request.width;result.height=request.height;
            result.rgb.assign(std::size_t(request.width)*request.height*3,1);return result;};
        const auto tool=a::multimodalTools(config)[0];
        const auto result=tool.execute({{"prompt","x"}},context(root));
        CTEST_COMPARE(steps,20);
        tool.execute({{"prompt","x"},{"model","zip64"}},context(root));CTEST_COMPARE(steps,20);
        tool.execute({{"prompt","x"},{"model","duplicate"}},context(root));CTEST_COMPARE(steps,20);
        CTEST_COMPARE(iiFileProvider::fsio::PathInfo(root.path()).names({.kind=iiFileProvider::fsio::Listing::Kind::directories}).size(),0);
    }
    void ggufMetadataCannotReplaceHostOptions() {
        agent_ctest::Workspace root;
        PresentationCleanup cleanup{path(root.path())};
        CTEST_CHECK(root.isValid());std::atomic_int calls=0;
        const auto moss=root.join("opaque.gguf"),other=root.join("MOSS-Image.gguf"),broken=root.join("broken.gguf"),krea=root.join("other.gguf");
        write(moss,gguf({{"general.architecture","moss_image"},
            {"iild.generation_parameters","{\"steps\":999,\"width\":1024}"}}));
        write(other,gguf({{"general.name","MOSS-Image-Base"},{"general.architecture","other"}}));
        write(other+".model.json",json({{"iild.model_family","moss-image"}}));
        write(krea,gguf({{"general.architecture","krea2"}}));
        auto truncated=gguf({{"general.architecture","moss_image"},{"another","x"}});truncated.erase(truncated.size()-(2));write(broken,truncated);
        auto config=services(root,calls);config.image->width=8;config.image->height=8;config.image->steps=23;
        config.maximumImageDimension=64;config.image->modelPath=path(moss);
        config.imageModels={{"other",path(other)},{"broken",path(broken)},{"krea",path(krea)}};
        iiLocalDiffusion::NativeGenerationRequest observed;
        config.imageExecutor=[&](const auto& request,const auto&,const auto&) {++calls;observed=request;
            iiLocalDiffusion::NativeGenerationResult result;result.width=request.width;result.height=request.height;
            result.rgb.assign(std::size_t(request.width)*request.height*3,1);return result;};
        auto tool=a::multimodalTools(config)[0];
        tool.execute({{"prompt","x"}},context(root));CTEST_COMPARE(observed.steps,23);CTEST_COMPARE(observed.width,8);
        tool.execute({{"prompt","x"},{"model","other"}},context(root));CTEST_COMPARE(observed.steps,23);
        tool.execute({{"prompt","x"},{"model","broken"}},context(root));CTEST_COMPARE(observed.steps,23);
        tool.execute({{"prompt","x"},{"model","krea"}},context(root));CTEST_COMPARE(observed.steps,23);
    }
    void pcmUsesTheBoundAudioBackendAndRejectsInvalidOutput() {
        agent_ctest::Workspace root;
        CTEST_CHECK(root.isValid());
        auto backend=std::make_shared<Audio>(); a::MultimodalServices config;
        config.outputDirectory=root.path();
        config.audio=std::make_shared<iiAudioGen::Generator>(backend);
        auto tools=a::multimodalTools(config); CTEST_COMPARE(tools.size(),1);
        auto result=tools[0].execute({{"prompt","a bell"},{"duration_seconds",0.02},{"sample_rate",16000}},context(root.path()));
        CTEST_COMPARE(result.data["provider"],"iiAudioGen"); CTEST_COMPARE(backend->calls.load(),1);
        CTEST_COMPARE(result.data["frames"].integer(),320);
        const auto bytes=ii::core::decode_base64(result.content[0].object()["data"].text()).value();
        CTEST_CHECK(bytes.starts_with("RIFF")); CTEST_COMPARE(bytes.substr(8,4),std::string("WAVE"));
        const auto path=iiFileProvider::fsio::path(result.data["path"].text());
        const auto published=iiFileProvider::native::File::read(path);
        CTEST_COMPARE(std::string(published.data(),std::ptrdiff_t(published.size())),bytes);
        backend->invalid=true;
        CTEST_THROWS(iiLocalLLM::Error,tools[0].execute({{"prompt","bell"},{"duration_seconds",0.02}},context(root.path())));
        iiFileProvider::native::Presentation::cancelPending(path);
        CTEST_CHECK(iiFileProvider::native::File::remove(path));
    }
    void cancellationAfterAnAudioCallDoesNotPublishPartialOutput() {
        agent_ctest::Workspace root; auto c=context(root); auto backend=std::make_shared<Audio>();
        backend->during=[token=c.cancellation]{token.cancel();};
        a::MultimodalServices config;config.outputDirectory=iiFileProvider::fsio::path(root.path());
        config.audio=std::make_shared<iiAudioGen::Generator>(backend);
        auto tools=a::multimodalTools(config);
        CTEST_THROWS(iiLocalLLM::Error,tools[0].execute({{"prompt","bell"},{"duration_seconds",0.02}},c));
        CTEST_CHECK(iiFileProvider::fsio::PathInfo(root.path()).names({.kind=iiFileProvider::fsio::Listing::Kind::files}).empty());
    }
    void requestedPcmBudgetIsEnforcedBeforeBackendExecution() {
        agent_ctest::Workspace root;auto backend=std::make_shared<Audio>();a::MultimodalServices config;
        config.outputDirectory=iiFileProvider::fsio::path(root.path());
        config.audio=std::make_shared<iiAudioGen::Generator>(backend);
        config.maximumArtifactBytes=1024;config.maximumInlineBytes=512;
        auto tools=a::multimodalTools(config);
        CTEST_THROWS(iiLocalLLM::Error,tools[0].execute({{"prompt","bell"},{"duration_seconds",1}},context(root)));
        CTEST_COMPARE(backend->calls.load(),0);CTEST_CHECK(iiFileProvider::fsio::PathInfo(root.path()).names({.kind=iiFileProvider::fsio::Listing::Kind::files}).empty());
    }
    void realNativeDiffusionAdapterReturnsItsModelError() {
        agent_ctest::Workspace root; std::atomic_int calls=0;auto config=services(root,calls);
        config.imageExecutor={};config.image->modelPath=iiFileProvider::fsio::path(root.path())/"missing.gguf";
        auto tools=a::multimodalTools(config);
        try {
            tools[0].execute({{"prompt","red"},{"width",8},{"height",8}},context(root));
            agent_ctest::fail(__FILE__, __LINE__, "The missing native model unexpectedly generated an image");
        } catch(const iiLocalLLM::Error& error) {
            // RuntimeUnavailable would indicate a broken adapter/dependency
            // installation rather than reaching the real native model call.
            CTEST_COMPARE(error.code(),iiLocalLLM::ErrorCode::RuntimeFailure);
        }
        CTEST_COMPARE(calls.load(),0);CTEST_CHECK(iiFileProvider::fsio::PathInfo(root.path()).names({.kind=iiFileProvider::fsio::Listing::Kind::files}).empty());
    }
    void engineCarriesGeneratedMediaAndHostDecisionAcrossTurns() {
        agent_ctest::Workspace root; std::atomic_int calls=0;
        auto registry=std::make_shared<a::ToolRegistry>();
        a::EngineOptions options;options.sessionsDirectory=root.join("sessions");
        options.multimodal=services(root,calls);
        options.skills.enabled=false;options.projectContext.enabled=false;options.compaction.automatic=false;
        options.decision.valueUnit="USD";
        options.decision.profiles={{"run",100,10,1,0.95L},{"GenerateImage",100,10,1,0.95L}};
        a::Engine engine(std::make_shared<Model>(),registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),options);
        const auto session=engine.createSession("host-text-model",root.path());
        const auto result=engine.run({session.id,"make a red image"}).result.get();
        CTEST_CHECK_MESSAGE(result.status==a::RunStatus::Completed,(result.errorMessage).c_str());
        CTEST_COMPARE(result.text,"image received");CTEST_COMPARE(calls.load(),1);
        auto stored=engine.session(session.id);bool found=false;
        for(const auto& message:stored.messages)if(message.role==a::MessageRole::Tool&&!message.content.empty())found=true;
        CTEST_CHECK(found);CTEST_CHECK(!result.decision.empty());
    }
    void authenticatedClientsGetSeparateProviderDirectories() {
        agent_ctest::Workspace root;std::atomic_int calls=0;iiFileProvider::fsio::ensureDirectory(root.join("work"));
        a::ApiOptions config;config.workingDirectory=root.join("work");config.stateDirectory=root.join("state");
        config.clientTokens={{"first",std::string(48,'a')},{"second",std::string(48,'b')}};
        config.engine.multimodal=services(root,calls);
        config.engine.skills.enabled=false;config.engine.projectContext.enabled=false;config.engine.compaction.automatic=false;
        config.engine.decision.valueUnit="USD";
        config.engine.decision.profiles={{"run",100,10,1,0.95L},{"GenerateImage",100,10,1,0.95L}};
        a::Api api(std::make_shared<Model>(),std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),config);
        for(const auto& token:{std::string(48,'a'),std::string(48,'b')}) {
            const auto session=api.dispatch("agent.sessions.create",{{"model","host-model"}},token).result.get().object();
            const auto result=api.dispatch("agent.run",{{"session_id",session["session_id"]},{"prompt","make red"}},token).result.get().object();
            CTEST_CHECK_MESSAGE(result["status"]=="completed",(std::string(ii::json::serialize(result))).c_str());
            const auto info=api.dispatch("agent.info",{},token).result.get().object();
            CTEST_CHECK(info["multimodal"].object()["image_generation"].flag());
        }
        CTEST_COMPARE(calls.load(),2);
        const auto clients=iiFileProvider::fsio::PathInfo(root.join("state")).names({.kind=iiFileProvider::fsio::Listing::Kind::directories});
        CTEST_COMPARE(clients.size(),2);
        for(const auto& client:clients)
            CTEST_COMPARE(iiFileProvider::fsio::PathInfo(root.join("state/")+client+"/generated").names({.suffix=".png", .kind=iiFileProvider::fsio::Listing::Kind::files}).size(),1);
        CTEST_CHECK(iiFileProvider::fsio::PathInfo(root.path()).names({.suffix=".png", .kind=iiFileProvider::fsio::Listing::Kind::files}).empty());
    }
};
int main(int argc, char** argv)
{
    
    if (argc > 2) {
        std::cerr << "Expected at most one test case name\n";
        return 2;
    }
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    MultimodalServicesTests tests;
    runner.run("disabledServicesDoNotAdvertiseGeneration", [&] { tests.disabledServicesDoNotAdvertiseGeneration(); });
    runner.run("imageIsAValidPngAndProviderFileWithInlineMedia", [&] { tests.imageIsAValidPngAndProviderFileWithInlineMedia(); });
    runner.run("validationCancellationAndPermissionPreventSideEffects", [&] { tests.validationCancellationAndPermissionPreventSideEffects(); });
    runner.run("imageInputsAreNotRewrittenByHooksOrPermissionResponses", [&] { tests.imageInputsAreNotRewrittenByHooksOrPermissionResponses(); });
    runner.run("imageSeedAndExplicitValuesReachTheExecutorWithoutNarrowing", [&] { tests.imageSeedAndExplicitValuesReachTheExecutorWithoutNarrowing(); });
    runner.run("nativeAdapterRejectsMissingModelAndOversizeDefaultsBeforeInference", [&] { tests.nativeAdapterRejectsMissingModelAndOversizeDefaultsBeforeInference(); });
    runner.run("imageBackendResolvesOnlyUnspecifiedValuesAndReportsActualSettings", [&] { tests.imageBackendResolvesOnlyUnspecifiedValuesAndReportsActualSettings(); });
    runner.run("imageModelSelectionKeepsHostAndExplicitOptions", [&] { tests.imageModelSelectionKeepsHostAndExplicitOptions(); });
    runner.run("embeddedMetadataDoesNotReplaceHostOptions", [&] { tests.embeddedMetadataDoesNotReplaceHostOptions(); });
    runner.run("packagedModelsAreForwardedWithoutMetadataOverrides", [&] { tests.packagedModelsAreForwardedWithoutMetadataOverrides(); });
    runner.run("ggufMetadataCannotReplaceHostOptions", [&] { tests.ggufMetadataCannotReplaceHostOptions(); });
    runner.run("pcmUsesTheBoundAudioBackendAndRejectsInvalidOutput", [&] { tests.pcmUsesTheBoundAudioBackendAndRejectsInvalidOutput(); });
    runner.run("cancellationAfterAnAudioCallDoesNotPublishPartialOutput", [&] { tests.cancellationAfterAnAudioCallDoesNotPublishPartialOutput(); });
    runner.run("requestedPcmBudgetIsEnforcedBeforeBackendExecution", [&] { tests.requestedPcmBudgetIsEnforcedBeforeBackendExecution(); });
    runner.run("realNativeDiffusionAdapterReturnsItsModelError", [&] { tests.realNativeDiffusionAdapterReturnsItsModelError(); });
    runner.run("engineCarriesGeneratedMediaAndHostDecisionAcrossTurns", [&] { tests.engineCarriesGeneratedMediaAndHostDecisionAcrossTurns(); });
    runner.run("authenticatedClientsGetSeparateProviderDirectories", [&] { tests.authenticatedClientsGetSeparateProviderDirectories(); });
    return runner.result();
}
