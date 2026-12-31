#pragma once


#include <PathInfo.h>

#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <filesystem>

#include "PrivateFile.h"
#include <iiMultimodalAgent/agent/MultimodalTools.h>
#include <iiAudioGen/Diffusers.h>

namespace iiLocalLLMClient {
inline iiMultimodalAgent::agent::MultimodalServices multimodalConfig(const std::string& path, const std::string& workspace) {
    using iiLocalLLM::Error; using iiLocalLLM::ErrorCode;
    iiMultimodalAgent::agent::MultimodalServices services;
    if (path.empty()) return services;
    auto require=[](bool ok,const char* message){if(!ok)throw Error(ErrorCode::InvalidArgument,message);};
    const auto canonical=iiFileProvider::fsio::PathInfo(path).canonical();
    require(!canonical.empty() && canonical!=workspace && !canonical.starts_with(workspace.ends_with('/')?workspace:workspace+'/'),
        "Multimodal host configuration must be outside the agent workspace");
    const auto document=ii::json::read_document(readPrivateFile(path,1024*1024)).value_or(ii::json::Item{});
    require(document.is_object(),"Multimodal configuration must be an object");
    auto fields=[&](const ii::json::Object& object,std::vector<std::string> allowed){for(auto it=object.begin();it!=object.end();++it)require(std::ranges::contains(allowed,it->first),"Unknown multimodal configuration field");};
    auto file=[&](const ii::json::Object& object,const char* key){
        const auto value=object.field(std::string_view(key));require(value.is_text()&&!value.text().empty(),"A configured model/runtime path is required");
        const auto resolved=iiFileProvider::fsio::PathInfo(value.text()).canonical();require(!resolved.empty(),"Configured model/runtime path does not exist");
        return iiFileProvider::fsio::path(resolved);
    };
    const auto root=document.object();fields(root,{"image","audio","speech"});
    for(auto it=root.begin();it!=root.end();++it)require(it->second.is_object(),"Multimodal providers must be objects");
    if(root.contains("image")) {
        const auto image=root["image"].object();fields(image,{"model","models"});
        services.image=iiLocalDiffusion::NativeGenerationRequest{};services.image->modelPath=file(image,"model");
        services.image->width=0;services.image->height=0;services.image->steps=0;
        services.image->seed=std::get<std::int64_t>(iiLocalDiffusion::ImageParameters::defaults().values.at("seed"));
        if(image.contains("models")) {
            require(image["models"].is_object(),"Image models must be an object of host-owned paths");
            const auto models=image["models"].object();
            require(models.size()<=128,"Too many image model IDs");
            for(auto it=models.begin();it!=models.end();++it) {
                const auto id=it->first;
                require(iiMultimodalAgent::agent::validImageModelId(id),"Invalid image model ID");
                require(it->second.is_text()&&!it->second.text().empty(),"A configured image model path is required");
                const auto resolved=iiFileProvider::fsio::PathInfo(it->second.text()).canonical();
                require(!resolved.empty(),"Configured image model path does not exist");
                services.imageModels.emplace(id,iiFileProvider::fsio::path(resolved));
            }
        }
    }
    if(root.contains("audio")) {
        const auto audio=root["audio"].object();fields(audio,{"backend","model","python","device"});
        require(audio["backend"].text()=="diffusers","The CLI audio backend must explicitly select diffusers");
        iiAudioGen::DiffusersOptions options;options.pythonExecutable=file(audio,"python");
        if(audio.contains("device")){require(audio["device"].is_text(),"Audio device must be a string");options.device=audio["device"].text();}
        const auto model=file(audio,"model");
        services.audio=std::make_shared<iiAudioGen::Generator>(iiAudioGen::createDiffusersBackend(options));
        const auto loaded=services.audio->loadModel(model);
        if(!loaded)throw Error(ErrorCode::RuntimeFailure,std::string(loaded.error().message));
    }
    if(root.contains("speech")) {
        const auto speech=root["speech"].object();fields(speech,{"bundled","model","configuration","phonemizer_data"});
        auto voice=[&] {
            if(speech.contains("bundled")) {
                require(speech.size()==1&&speech["bundled"].is_boolean()&&speech["bundled"].flag(),"Bundled speech cannot be mixed with custom model paths");
                return iiVoiceOver::VoiceModel::bundled();
            }
            iiVoiceOver::ModelFiles files;files.model=file(speech,"model");files.phonemizer_data=file(speech,"phonemizer_data");
            if(speech.contains("configuration"))files.configuration=file(speech,"configuration");
            return iiVoiceOver::VoiceModel::load(std::move(files));
        }();
        if(!voice)throw Error(ErrorCode::RuntimeFailure,std::string(voice.error().message));
        services.speech=std::make_shared<iiVoiceOver::SpeechSynthesizer>(std::move(*voice));
    }
    return services;
}
}
