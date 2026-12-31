#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include "RuntimeMount.h"
#include "../Harness/State.h"

namespace iiMultimodalAgent::agent {
RunRequest withInputs(RunRequest request, std::span<const ii::harness::Input> inputs, VideoFrames video) {
    namespace h = ii::harness;
    if (inputs.empty() || inputs.size() > 64)
        throw Error(ErrorCode::InvalidArgument, "Expected between 1 and 64 mounted inputs");
    for (const auto& item : inputs) {
        if (item.kind < h::Kind::text || item.kind > h::Kind::application || item.mime.empty() ||
            item.mime.size() > 128 || !h::detail::text_valid(item.mime) || item.data.empty())
            throw Error(ErrorCode::InvalidArgument, "Invalid mounted input");
        auto mime = std::string(item.mime);
        if (item.kind == h::Kind::image || item.kind == h::Kind::audio) {
            auto bytes = std::string(item.data.data(), static_cast<std::ptrdiff_t>(item.data.size()));
            request.content.push_back(ii::json::Object{{"type", item.kind == h::Kind::image ? "image" : "audio"},
                                               {"mimeType", mime},
                                               {"data", std::string(ii::core::encode_base64(bytes))}});
        } else if (item.kind == h::Kind::video) {
            if (!video)
                throw Error(ErrorCode::InvalidArgument, "A host video decoder is required");
            request.content.push_back(ii::json::Object{{"type", "video"}, {"frames", video(item)}});
        } else {
            if (!h::detail::text_valid(item.data))
                throw Error(ErrorCode::InvalidArgument, "Expected UTF-8 input");
            if (!request.prompt.empty())
                request.prompt += '\n';
            auto text = std::string(item.data);
            if (item.kind == h::Kind::text)
                request.prompt += text;
            else
                request.prompt += std::string(
                    ii::json::serialize(
                        ii::json::Object{{"kind", static_cast<int>(item.kind)}, {"mime", mime}, {"data", text}}));
        }
    }
    return request;
}
} // namespace iiMultimodalAgent::agent
