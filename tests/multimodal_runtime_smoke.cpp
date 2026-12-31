#include <zlib.h>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <cstdint>
#include <AgentFiles.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <MediaContent.h>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool ok,const char* text){if(!ok)throw std::runtime_error(text);}
ii::json::Object block(std::string path,std::string type,std::string mime) {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openRead(file,filePathForIO),"Cannot read media fixture");
    return {{"type",type},{"mimeType",mime},{"data",std::string(ii::core::encode_base64(agent_files::read(file,file.size())))}};
}
std::string solidPng() {
    auto be=[](std::uint32_t value){std::string bytes;for(int shift:{24,16,8,0})bytes.push_back(char(value>>shift));return bytes;};
    auto chunk=[&](std::string type,const std::string& data) {
        const auto payload=type+data;std::uint32_t crc=0xffffffff;
        for(const auto byte:payload){crc^=static_cast<unsigned char>(byte);for(int i=0;i<8;++i)crc=(crc>>1)^(0xedb88320u&std::uint32_t(-int(crc&1)));}
        return be(data.size())+payload+be(~crc);
    };
    constexpr int size=2048;
    std::string png=ii::core::decode_hex("89504e470d0a1a0a").value();
    png+=chunk("IHDR",be(size)+be(size)+ii::core::decode_hex("0802000000").value());
    const std::string rows(size*(size*3+1),'\0');uLongf length=compressBound(rows.size());
    std::string encoded(length,'\0');
    require(compress2(reinterpret_cast<Bytef*>(encoded.data()),&length,reinterpret_cast<const Bytef*>(rows.data()),rows.size(),9)==Z_OK,"Cannot compress test PNG");
    encoded.resize(length);png+=chunk("IDAT",encoded);
    return png+chunk("IEND",{});
}
}
int main(int argc,char** argv) {
    const auto args=std::vector<std::string>(argv,argv+argc);if(args.size()!=5)return 2;
    try {
        const bool audio=args[1]=="audio";require(audio||args[1]=="vision","Expected audio or vision mode");
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create native fixture");
        ServiceOptions options;options.modelsDirectory=root.join("Models");options.defaultContextTokens=8192;
        Service service(options);auto record=service.installModel(args[2]).get();
        require(service.verifyModel(record.uri).get().valid,"Native model package integrity failed");
        const auto info=service.loadModel({record.uri,8192}).get();
        auto model=std::make_shared<a::ServiceModel>(service);
        auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions engineOptions;engineOptions.sessionsDirectory=root.join("sessions");engineOptions.skills.enabled=false;
        engineOptions.projectContext.enabled=false;engineOptions.compaction.automatic=false;
        const auto required=audio?Modalities(5):Modalities(11);
        engineOptions.decision.modelRoutes={{"text",record.uri,1},{"native",record.uri,required}};
        engineOptions.decision.inputs=[](const a::DecisionRequest& request) {
            a::DecisionInput input{"test-value"};for(const auto& candidate:request.candidates)
                input.estimates.push_back({candidate.id,100,10,candidate.name=="model:text"?0.0L:1.0L,0.9L});return input;
        };
        a::Engine engine(model,registry,policy,engineOptions);
        const auto media=block(args[3],audio?"audio":"image",audio?"audio/wav":"image/png");
        auto session=engine.createSession(record.uri,root.path(),audio?"Transcribe the speech accurately.":"Describe the image accurately in one short sentence.");
        a::RunRequest request;request.sessionId=session.id;request.prompt=audio?"What words are spoken?":"What is the main color of this image?";
        request.generation.maxTokens=96;request.generation.temperature=0;request.content={media};
        auto response=engine.run(request).result.get();
        if(response.status!=a::RunStatus::Completed)throw Error(response.errorCode,response.errorMessage);
        require(!ii::core::trim_ascii(response.text).empty()&&response.usage.promptTokens>0,"Native media generation produced no answer or budget");
        require(response.routing["selected_candidate_id"]=="native","Native route was not selected");
        require(engine.session(session.id).messages.front().content==request.content,"Transcript lost media bytes");
        a::ModelRequest measured;measured.model=record.uri;measured.messages={a::Message{"measure",a::MessageRole::User,request.prompt}};
        const auto textBudget=model->measure(measured,{});measured.messages.front().content=request.content;
        const auto mediaBudget=model->measure(measured,{});
        require(textBudget&&mediaBudget&&mediaBudget->inputTokens>textBudget->inputTokens,"Native budget omitted media embeddings");
        ii::json::Object report{{"mode",args[1]},{"status","completed"},{"runtime",info.execution.runtime},{"backend",enumName(info.execution.device.backend)},
            {"answer",response.text},{"routing",response.routing},{"text_input_tokens",textBudget->inputTokens},{"media_input_tokens",mediaBudget->inputTokens},
            {"run",a::toJson(response)}};
        if(!audio) {
            auto frame=media;frame["timestamp_ms"]=0;
            auto next=block(iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(args[3]).parent()).join("blue.png"),"image","image/png");next["timestamp_ms"]=1000;
            session=engine.createSession(record.uri,root.path(),"Describe the sequence of frames in one sentence.");request.sessionId=session.id;
            request.prompt="Describe the two frames in time order.";request.content={ii::json::Object{{"type","video"},{"frames",ii::json::Array{frame,next}}}};
            const auto video=engine.run(request).result.get();
            if(video.status!=a::RunStatus::Completed)throw Error(video.errorCode,video.errorMessage);
            require(!video.text.empty()&&video.routing["required_modalities"]==11,"Native video frames did not reach generation");
            report["video"]=a::toJson(video);
            measured.messages.front().content=request.content;const auto videoBudget=model->measure(measured,{});
            require(videoBudget&&videoBudget->inputTokens>mediaBudget->inputTokens,"Video token budget omitted frames");
            report["video_input_tokens"]=videoBudget->inputTokens;
            // A changed image must not reuse text-only KV prefixes.
            auto repeat=service.converse(ConversationRequest{record.uri,ii::json::Array{ii::json::Object{{"role","user"},{"content",ii::json::Array{media}}}}, {},"auto","media-cache",request.generation}).result.get();
            require(repeat.errorCode==ErrorCode::None&&repeat.usage.cachedTokens==0,"Media cache reused an invalid text prefix");
            report["media_cached_tokens"]=repeat.usage.cachedTokens;
            // Individually valid compressed images must share one decoded-media budget.
            auto excessive=measured;excessive.messages.front().content={};
            const ii::json::Object large{{"type","image"},{"mimeType","image/png"},{"data",std::string(ii::core::encode_base64(solidPng()))}};
            for(int i=0;i<11;++i)excessive.messages.front().content.push_back(large);
            bool bounded=false;try{model->measure(excessive,{});}catch(const Error& error){bounded=error.code()==ErrorCode::ResourceLimit;}
            require(bounded,"Multiple decoded images exceeded the request media budget");report["aggregate_media_budget_rejected"]=true;
        }
        auto bad=measured;bad.messages.front().content={audio?ii::json::Object{{"type","image"},{"mimeType","image/png"},{"data",media["data"]}}
            :ii::json::Object{{"type","audio"},{"mimeType","audio/wav"},{"data",media["data"]}}};
        bool rejected=false;try{model->measure(bad,{});}catch(const Error& error){rejected=error.code()==ErrorCode::RuntimeUnavailable||error.code()==ErrorCode::InvalidArgument;}
        require(rejected,"Unsupported or mismatched modality was silently consumed");report["unsupported_modality_rejected"]=true;
        service.unloadModel(record.uri).get();
        iiFileProvider::native::AtomicSave output;require(agent_files::stage(output,iiFileProvider::fsio::path(args[4])),"Cannot create native report");
        const auto bytes=ii::json::serialize(report);require(agent_files::write(output.device(),bytes)==bytes.size()&&output.commit().succeeded,"Cannot save native report");
        std::cout<<bytes.data();return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
