#include <zlib.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/MultimodalTools.h>
#include <iiMultimodalAgent/detail/ImageLoader.h>
#include <iiFileProviderNative.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool condition, const char* message, ErrorCode code = ErrorCode::InvalidArgument) {
    if (!condition) throw Error(code, std::string(message));
}
std::string pathText(const std::filesystem::path& path) {
    const auto utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), std::ptrdiff_t(utf8.size()));
}
std::string prompt(const ii::json::Object& args, const char* key) {
    const auto value = args.field(std::string_view(key));
    require(value.is_text(), "A text prompt is required");
    const auto text = value.text();
    require(!ii::core::trim_ascii(text).empty() && !text.contains('\0') && text.size() <= 4096,
        "Prompt must contain 1..4096 UTF-8 bytes without NUL");
    return text;
}
int integer(const ii::json::Object& args, const char* key, int fallback, int minimum, int maximum) {
    const auto value = args.field(std::string_view(key));
    if (value.missing()) return fallback;
    require(value.is_number() && std::isfinite(value.number()) && value.number() == value.int32()
        && value.int32() >= minimum && value.int32() <= maximum, "Invalid integer generation option");
    return value.int32();
}
std::int64_t imageSeed(const ii::json::Object& args, std::int64_t fallback) {
    const auto value = args.field("seed");
    if (value.missing()) return fallback;
    const auto number = value.number(std::numeric_limits<double>::quiet_NaN());
    const auto parsed = value.integer();
    require(value.is_number() && std::isfinite(number) && std::trunc(number) == number
        && value == ii::json::Item(parsed), "Image seed must be a signed 64-bit integer");
    return parsed;
}
void fields(const ii::json::Object& args, const std::vector<std::string>& allowed) {
    for (auto it = args.begin(); it != args.end(); ++it)
        require(std::ranges::contains(allowed, it->first), "Unknown generation option");
}
ii::json::Object numberSchema(double minimum, double maximum, bool integral = true) {
    return {{"type", integral ? "integer" : "number"}, {"minimum", minimum}, {"maximum", maximum}};
}
ii::json::Object schema(ii::json::Object properties, const char* required) {
    return {{"type", "object"}, {"properties", properties}, {"required", ii::json::Array{required}}, {"additionalProperties", false}};
}
void append32(std::string& bytes, std::uint32_t value) {
    for (int shift : {24, 16, 8, 0}) bytes.push_back(char((value >> shift) & 255));
}
void chunk(std::string& png, const char* kind, const std::string& payload) {
    append32(png, std::uint32_t(payload.size()));
    const std::string input = std::string(kind, 4) + payload;
    png += input;
    std::uint32_t crc = 0xffffffffU;
    for (const auto byte : input) {
        crc ^= static_cast<unsigned char>(byte);
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    append32(png, crc ^ 0xffffffffU);
}
std::string pngBytes(const iiLocalDiffusion::NativeGenerationResult& image, const ii::json::Object& settings) {
    std::string header;
    append32(header, std::uint32_t(image.width)); append32(header, std::uint32_t(image.height));
    header += ii::core::decode_hex("0802000000").value(); // 8-bit RGB, PNG filter/compression/interlace 0.
    std::string scanlines;
    scanlines.reserve(std::ptrdiff_t(image.rgb.size()) + image.height);
    for (int row = 0; row < image.height; ++row) {
        scanlines.push_back(char(0));
        scanlines.append(reinterpret_cast<const char*>(image.rgb.data()) + std::size_t(row) * image.width * 3,
            std::ptrdiff_t(image.width) * 3);
    }
    std::string png = ii::core::decode_hex("89504e470d0a1a0a").value();
    chunk(png, "IHDR", header);
    uLongf length=compressBound(scanlines.size());
    std::string compressed(length,'\0');
    if(compress2(reinterpret_cast<Bytef*>(compressed.data()),&length,
                 reinterpret_cast<const Bytef*>(scanlines.data()),scanlines.size(),6)!=Z_OK)
        throw Error(ErrorCode::RuntimeFailure,"Unable to compress PNG raster");
    compressed.resize(length);chunk(png,"IDAT",compressed);
    std::string metadata("iiSDK.Generation");
    metadata.append(5, char(0)); // keyword terminator, uncompressed, method, language, translated keyword
    metadata += ii::json::serialize(settings);
    chunk(png, "iTXt", metadata);
    chunk(png, "IEND", {});
    return png;
}
struct State {
    MultimodalServices services;
    ReportingImageExecutor reportingImageExecutor;
    std::timed_mutex mutex;
};
class Lease {
public:
    Lease(State& state, const CancellationToken& token) : lock(state.mutex, std::defer_lock) {
        while (!lock.try_lock_for(std::chrono::milliseconds(10))) token.throwIfCancelled();
        token.throwIfCancelled();
    }
private:
    std::unique_lock<std::timed_mutex> lock;
};
std::filesystem::path destination(const State& state, const char* extension) {
    return state.services.outputDirectory / (iiLocalLLM::detail::requestId() + extension);
}
ToolResult artifact(const State& state, const std::filesystem::path& path, const std::string& bytes,
    const char* mime, const char* modality, const char* provider, ii::json::Object details = {}) {
    details.set("path", pathText(path)); details.set("mime_type", mime);
    details.set("bytes", std::int64_t(bytes.size())); details.set("provider", provider);
    details.set("modality", modality);
    const bool inlineMedia = state.services.inlineMedia && std::size_t(bytes.size()) <= state.services.maximumInlineBytes;
    details.set("inline_media", inlineMedia);
    ToolResult result{std::string("Generated ") + std::string(modality) + ": " + pathText(path), details};
    if (inlineMedia)
        result.content.push_back(ii::json::Object{{"type", modality}, {"mimeType", mime}, {"data", std::string(ii::core::encode_base64(bytes))}});
    return result;
}
ToolResult waveArtifact(State& state, const iiVoiceOver::SpeechAudio& audio, const ToolContext& context, const char* provider) {
    require(audio.sample_rate >= 8000 && audio.sample_rate <= 384000 && audio.channels >= 1 && audio.channels <= 8,
        "Backend returned an invalid PCM format", ErrorCode::ProtocolError);
    require(!audio.samples.empty() && audio.samples.size() % audio.channels == 0
        && audio.samples.size() <= (state.services.maximumArtifactBytes - 44) / 2,
        "PCM output exceeds the artifact budget", ErrorCode::ResourceLimit);
    require(double(audio.samples.size()) / audio.channels / audio.sample_rate <= state.services.maximumAudioSeconds + 1.0 / audio.sample_rate,
        "PCM output exceeds the duration budget", ErrorCode::ResourceLimit);
    for (const auto sample : audio.samples)
        require(std::isfinite(sample), "Backend returned non-finite PCM", ErrorCode::ProtocolError);
    context.cancellation.throwIfCancelled();
    const auto path = destination(state, ".wav");
    const auto utf8Path = path.u8string();
    const std::string_view pathView(reinterpret_cast<const char*>(utf8Path.data()), utf8Path.size());
    require(!pathView.empty() && pathView.find('\0') == std::string_view::npos && iiVoiceOver::isValidUtf8(pathView),
        "Invalid WAV destination", ErrorCode::RuntimeFailure);
    const auto wave = audio.waveBytes();
    require(bool(wave), wave ? "" : wave.error().message.c_str(), ErrorCode::RuntimeFailure);
    try { iiFileProvider::native::File::create(path, *wave); }
    catch (const std::exception& error) { require(false, error.what(), ErrorCode::RuntimeFailure); }
    const auto bytes = iiFileProvider::native::File::read(path, state.services.maximumArtifactBytes);
    return artifact(state, path, std::string(bytes.data(), std::ptrdiff_t(bytes.size())), "audio/wav", "audio", provider,
        {{"sample_rate", std::int64_t(audio.sample_rate)}, {"channels", audio.channels}, {"frames", std::int64_t(audio.samples.size() / audio.channels)}});
}
iiLocalDiffusion::NativeImageExecution nativeImage(const iiLocalDiffusion::NativeGenerationRequest& request,
    const CancellationToken& token, const iiLocalDiffusion::NativeProgressCallback& progress, int maximumImageDimension) {
    std::atomic_bool cancelled{token.isCancelled()};
    std::jthread bridge([token, &cancelled](std::stop_token stop) {
        while (!stop.stop_requested()) {
            if (token.isCancelled()) { cancelled.store(true); return; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    iiLocalDiffusion::NativeImageExecution result;
    detail::imageEntry()(&request, &cancelled, &progress, maximumImageDimension, &result);
    return result;
}
ii::json::Object stageSettings(const iiLocalDiffusion::NativeImageStageSettings& stage) {
    ii::json::Array loras;
    for (const auto& lora : stage.loras)
        loras.push_back(ii::json::Object{{"name",pathText(lora.path.filename())},{"strength",double(lora.strength)}});
    ii::json::Array sigmas;
    for (const auto sigma : stage.sigmas) sigmas.push_back(double(sigma));
    ii::json::Array hiresSigmas;
    for (const auto sigma : stage.hiresSigmas) hiresSigmas.push_back(double(sigma));
    ii::json::Object result{{"model",pathText(stage.modelPath.filename())},
        {"effective_model",pathText(stage.effectiveModelPath.filename())},{"q8_cache_used",stage.q8CacheUsed},
        {"model_family",std::string(stage.modelFamily)},
        {"vae",pathText(stage.vaePath.filename())},{"prompt",std::string(stage.prompt)},
        {"negative_prompt",std::string(stage.negativePrompt)},
        {"base_width",stage.baseWidth},{"base_height",stage.baseHeight},
        {"canvas_width",stage.canvasWidth},{"canvas_height",stage.canvasHeight},
        {"steps",stage.steps},{"seed",std::int64_t(stage.seed)},
        {"sampler",std::string(stage.samplerName)}, {"scheduler",std::string(stage.schedulerName)},
        {"cfg_scale",double(stage.cfgScale)},{"image_cfg_scale",double(stage.imageCfgScale)},
        {"distilled_guidance",double(stage.distilledGuidance)},{"hires",stage.hires},
        {"hires_upscaler",std::string(stage.hiresUpscalerName)},
        {"hires_steps",stage.hiresResolved ? ii::json::Item(stage.hiresSteps) : ii::json::Item(nullptr)},
        {"hires_strength",double(stage.hiresStrength)}, {"loras",loras},
        {"image_to_image",stage.imageToImage},{"sigmas",sigmas}};
    if (stage.hiresResolved) {
        result.set("hires_scheduler_steps",stage.hiresSchedulerSteps);
        result.set("hires_sigmas",hiresSigmas);
    }
    if (stage.imageToImage) result.set("image_strength",double(stage.imageStrength));
    if (std::isfinite(stage.flowShift)) result.set("flow_shift",double(stage.flowShift));
    return result;
}
Tool tool(const char* name, const char* description, const char* provider, const char* modality, ii::json::Object input) {
    Tool result;
    result.definition = {name, description, std::move(input)};
    result.definition.editsFiles = true;
    result.definition.metadata = {{"provider", provider}, {"output_modality", modality}};
    // Default permission rules ask for these tools; host Allow rules still apply.
    return result;
}
}

ii::json::Object multimodalCapabilities(const MultimodalServices& services) {
    return {{"text", true}, {"image_input", true}, {"audio_input", true}, {"video_frames_input", true},
        {"image_generation", services.image.has_value()}, {"audio_generation", bool(services.audio)},
        {"speech_synthesis", bool(services.speech)}};
}

std::vector<Tool> multimodalTools(MultimodalServices services) {
    return multimodalTools(std::move(services), {});
}

std::vector<Tool> multimodalTools(MultimodalServices services, ReportingImageExecutor imageExecutor) {
    require(services.maximumImageDimension >= 8 && services.maximumImageDimension <= 4096
        && std::isfinite(services.maximumAudioSeconds) && services.maximumAudioSeconds > 0 && services.maximumAudioSeconds <= 300
        && services.maximumArtifactBytes >= 1024 && services.maximumArtifactBytes <= 128 * 1024 * 1024
        && services.maximumInlineBytes <= services.maximumArtifactBytes,
        "Invalid multimodal generation budgets");
    require(services.image || services.imageModels.empty(), "Image model IDs require an image provider");
    require(!imageExecutor || (services.image && !services.imageExecutor), "A reporting image executor requires a single image provider");
    require(services.imageModels.size() <= 128, "Too many image model IDs");
    for (const auto& [id,path] : services.imageModels)
        require(validImageModelId(id) && !path.empty(), "Invalid host image model ID or path");
    if (!services.image && !services.audio && !services.speech) return {};
    require(!services.outputDirectory.empty() && std::filesystem::is_directory(services.outputDirectory),
        "An existing host-owned generation directory is required");
    services.outputDirectory = std::filesystem::canonical(services.outputDirectory);
    if (services.image) {
        require(!services.image->modelPath.empty(), "A host-owned diffusion model path is required");
        const auto validDimension = [&](int value) {
            return value == 0 || (value >= 8 && value <= services.maximumImageDimension && value % 8 == 0);
        };
        require(validDimension(services.image->width) && validDimension(services.image->height),
            "Default image dimensions exceed the host budget");
        require(services.image->steps >= 0 && services.image->steps <= 1000 && services.image->timeoutMilliseconds > 0,
            "Invalid host diffusion sampling options");
    }
    auto state = std::make_shared<State>(); state->services = std::move(services); state->reportingImageExecutor = std::move(imageExecutor);
    std::vector<Tool> tools;
    if (state->services.image) {
        ii::json::Array modelIds{"default"};
        for (const auto& [id,path] : state->services.imageModels) {
            (void)path;modelIds.push_back(std::string(id));
        }
        auto image = tool("GenerateImage", "Generate an image using the host's local diffusion model", "iiLocalDiffusion", "image",
            schema({{"prompt", ii::json::Object{{"type", "string"}}},
                {"model", ii::json::Object{{"type", "string"}, {"enum", modelIds},
                    {"description", "Host-configured image model ID; default uses the host's default model"}}},
                {"width", numberSchema(8, state->services.maximumImageDimension)},
                {"height", numberSchema(8, state->services.maximumImageDimension)}, {"steps", numberSchema(1, 1000)},
                {"seed", ii::json::Object{{"type", "integer"}}}}, "prompt"));
        image.definition.metadata.set("iimagent.preserve_arguments", true);
        image.execute = [state](const ii::json::Object& args, const ToolContext& context) {
            Lease lease(*state, context.cancellation);
            fields(args, {"prompt", "model", "width", "height", "steps", "seed"});
            auto request = *state->services.image;
            request.prompt = prompt(args, "prompt");
            std::string modelId="default";
            if (args.contains("model")) {
                require(args["model"].is_text(), "Image model must be a registered model ID");
                modelId=args["model"].text();
                if (modelId!="default") {
                    const auto found=state->services.imageModels.find(modelId);
                    require(found!=state->services.imageModels.end(), "Image model ID is not registered by the host");
                    request.modelPath=found->second;
                }
            }
            const auto source = [&](const char* key, int value) -> std::string {
                return args.contains(std::string_view(key)) ? "request" : value == 0 ? "backend_default" : "host";
            };
            const std::string widthSource=source("width",request.width), heightSource=source("height",request.height),
                stepsSource=source("steps",request.steps);
            request.width = integer(args, "width", request.width, 8, state->services.maximumImageDimension);
            request.height = integer(args, "height", request.height, 8, state->services.maximumImageDimension);
            request.steps = integer(args, "steps", request.steps, 1, 1000);
            request.seed = imageSeed(args, request.seed);
            require(request.width % 8 == 0 && request.height % 8 == 0, "Image dimensions must use an 8-pixel grid");
            context.cancellation.throwIfCancelled();
            const auto progress = [&](const iiLocalDiffusion::NativeGenerationProgress& p) {
                if (context.progress) context.progress({{"provider", "iiLocalDiffusion"}, {"step", p.step}, {"total", p.total}});
            };
            iiLocalDiffusion::NativeImageExecution execution;
            const bool reported = !state->services.imageExecutor;
            if (state->services.imageExecutor)
                execution.image = state->services.imageExecutor(request, context.cancellation, progress);
            else if (state->reportingImageExecutor)
                execution = state->reportingImageExecutor(request, context.cancellation, progress);
            else
                execution = nativeImage(request, context.cancellation, progress, state->services.maximumImageDimension);
            const auto& result = execution.image;
            context.cancellation.throwIfCancelled();
            require(!result.cancelled, "Image generation cancelled", ErrorCode::Cancelled);
            require(result.error.empty(), result.error.c_str(), ErrorCode::RuntimeFailure);
            require(result.width >= 8 && result.height >= 8
                && result.width <= state->services.maximumImageDimension && result.height <= state->services.maximumImageDimension
                && (request.width == 0 || result.width == request.width) && (request.height == 0 || result.height == request.height)
                && result.rgb.size() == std::size_t(result.width) * result.height * 3,
                "Backend returned an invalid RGB image", ErrorCode::ProtocolError);
            ii::json::Object requested{{"model",modelId},{"prompt",std::string(request.prompt)},
                {"width",request.width ? ii::json::Item(request.width) : ii::json::Item(nullptr)},
                {"height",request.height ? ii::json::Item(request.height) : ii::json::Item(nullptr)},
                {"steps",request.steps ? ii::json::Item(request.steps) : ii::json::Item(nullptr)},
                {"seed",std::int64_t(request.seed)},{"width_source",widthSource},{"height_source",heightSource},
                {"steps_source",stepsSource},{"seed_source",args.contains("seed") ? "request" : "host"}};
            ii::json::Object settings{{"report_status",reported ? "backend_reported" : "unreported"},
                {"requested",requested},{"output",ii::json::Object{{"width",result.width},{"height",result.height}}}};
            if (reported) {
                require(!execution.report.stages.empty(), "Image backend omitted applied generation settings", ErrorCode::ProtocolError);
                const auto& resolved = execution.report.resolvedRequest;
                require(resolved.width == result.width && resolved.height == result.height
                    && (request.steps == 0 || resolved.steps == request.steps)
                    && resolved.seed == request.seed && resolved.prompt == request.prompt
                    && resolved.modelPath == request.modelPath, "Image backend changed an explicit request", ErrorCode::ProtocolError);
                ii::json::Array stages;
                for (const auto& stage : execution.report.stages) {
                    require(stage.resolved, "Image backend returned unresolved generation settings", ErrorCode::ProtocolError);
                    stages.push_back(stageSettings(stage));
                }
                settings.set("resolved_request",ii::json::Object{{"width",resolved.width},{"height",resolved.height},
                    {"steps",resolved.steps},{"seed",std::int64_t(resolved.seed)}});
                settings.set("stages",stages);
                settings.set("reported_by",state->reportingImageExecutor ? "host_executor" : "iiLocalDiffusion");
            }
            const auto bytes = pngBytes(result, settings);
            require(std::size_t(bytes.size()) <= state->services.maximumArtifactBytes, "PNG exceeds the artifact budget", ErrorCode::ResourceLimit);
            const auto path = destination(*state, ".png");
            iiFileProvider::native::File::create(path, std::string_view(bytes.data(), std::size_t(bytes.size())));
            const auto effectiveSteps = reported ? execution.report.resolvedRequest.steps : request.steps;
            ii::json::Object details{{"width", result.width}, {"height", result.height}, {"model",modelId},
                {"steps",effectiveSteps ? ii::json::Item(effectiveSteps) : ii::json::Item(nullptr)},
                {"steps_source",stepsSource}, {"generation_settings",settings}};
            return artifact(*state, path, bytes, "image/png", "image", "iiLocalDiffusion", details);
        };
        tools.push_back(std::move(image));
    }
    if (state->services.audio) {
        auto audio = tool("GenerateAudio", "Generate sound using the host's loaded audio model", "iiAudioGen", "audio",
            schema({{"prompt", ii::json::Object{{"type", "string"}}}, {"duration_seconds", numberSchema(0.01, state->services.maximumAudioSeconds, false)},
                {"sample_rate", numberSchema(8000, 192000)}, {"channels", numberSchema(1, 8)}, {"seed", numberSchema(0, 2147483647)}}, "prompt"));
        audio.execute = [state](const ii::json::Object& args, const ToolContext& context) {
            Lease lease(*state, context.cancellation);
            fields(args, {"prompt", "duration_seconds", "sample_rate", "channels", "seed"});
            iiAudioGen::GenerationRequest request;
            request.prompt = prompt(args, "prompt");
            if (args.contains("duration_seconds")) {
                require(args["duration_seconds"].is_number(), "Audio duration must be numeric");
                request.durationSeconds = args["duration_seconds"].number();
            } else request.durationSeconds = std::min(5.0, state->services.maximumAudioSeconds);
            require(std::isfinite(request.durationSeconds) && request.durationSeconds > 0 && request.durationSeconds <= state->services.maximumAudioSeconds,
                "Audio duration exceeds the host budget");
            request.sampleRate = std::uint32_t(integer(args, "sample_rate", 44100, 8000, 192000));
            request.channels = std::uint16_t(integer(args, "channels", 1, 1, 8));
            require(std::ceil(request.durationSeconds * request.sampleRate) * request.channels
                <= double((state->services.maximumArtifactBytes - 44) / 2),
                "Requested PCM exceeds the artifact budget", ErrorCode::ResourceLimit);
            if (args.contains("seed")) request.seed = std::uint64_t(integer(args, "seed", 0, 0, 2147483647));
            const auto result = state->services.audio->generate(request);
            context.cancellation.throwIfCancelled();
            require(bool(result), result ? "" : result.error().message.c_str(), ErrorCode::RuntimeFailure);
            require(result->sampleRate == request.sampleRate && result->channels == request.channels,
                "Audio backend changed the requested PCM format", ErrorCode::ProtocolError);
            require(double(result->samples.size()) / result->channels / result->sampleRate <= request.durationSeconds + 1.0 / result->sampleRate,
                "Audio backend exceeded the requested duration", ErrorCode::ProtocolError);
            require(double(result->samples.size()) / result->channels / result->sampleRate <= state->services.maximumAudioSeconds + 1.0 / result->sampleRate,
                "Audio backend exceeded the duration budget", ErrorCode::ResourceLimit);
            return waveArtifact(*state, {result->samples, result->sampleRate, result->channels}, context, "iiAudioGen");
        };
        tools.push_back(std::move(audio));
    }
    if (state->services.speech) {
        auto speech = tool("Speak", "Synthesize speech with the host's local voice model", "iiVoiceOver", "audio",
            schema({{"text", ii::json::Object{{"type", "string"}}}}, "text"));
        speech.execute = [state](const ii::json::Object& args, const ToolContext& context) {
            Lease lease(*state, context.cancellation);
            fields(args, {"text"});
            const auto text = prompt(args, "text");
            std::stop_source stop;
            std::jthread bridge([token = context.cancellation, &stop](std::stop_token end) {
                while (!end.stop_requested()) {
                    if (token.isCancelled()) { stop.request_stop(); return; }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            });
            auto speechOptions = state->services.speechOptions;
            speechOptions.maximum_samples = std::min({speechOptions.maximum_samples,
                (state->services.maximumArtifactBytes - 44) / 2,
                std::size_t(state->services.maximumAudioSeconds * state->services.speech->model().metadata().sample_rate)});
            const auto result = state->services.speech->synthesize(text, speechOptions, stop.get_token());
            context.cancellation.throwIfCancelled();
            require(bool(result), result ? "" : result.error().message.c_str(), ErrorCode::RuntimeFailure);
            return waveArtifact(*state, *result, context, "iiVoiceOver");
        };
        tools.push_back(std::move(speech));
    }
    return tools;
}
} // namespace iiMultimodalAgent::agent
