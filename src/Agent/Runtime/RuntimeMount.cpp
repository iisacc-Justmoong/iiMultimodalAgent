#include "RuntimeMount.h"
#include "../Harness/State.h"
#include <QtCore/QJsonDocument>

namespace iiMultimodalAgent::agent {
RunRequest withInputs(RunRequest request, std::span<const ii::harness::Input> inputs, VideoFrames video) {
    namespace h = ii::harness;
    if (inputs.empty() || inputs.size() > 64)
        throw Error(ErrorCode::InvalidArgument, "Expected between 1 and 64 mounted inputs");
    for (const auto& item : inputs) {
        if (item.kind < h::Kind::text || item.kind > h::Kind::application || item.mime.empty() ||
            item.mime.size() > 128 || !h::detail::text_valid(item.mime) || item.data.empty())
            throw Error(ErrorCode::InvalidArgument, "Invalid mounted input");
        auto mime = QString::fromStdString(item.mime);
        if (item.kind == h::Kind::image || item.kind == h::Kind::audio) {
            auto bytes = QByteArray::fromRawData(item.data.data(), static_cast<qsizetype>(item.data.size()));
            request.content.append(QJsonObject{{"type", item.kind == h::Kind::image ? "image" : "audio"},
                                               {"mimeType", mime},
                                               {"data", QString::fromLatin1(bytes.toBase64())}});
        } else if (item.kind == h::Kind::video) {
            if (!video)
                throw Error(ErrorCode::InvalidArgument, "A host video decoder is required");
            request.content.append(QJsonObject{{"type", "video"}, {"frames", video(item)}});
        } else {
            if (!h::detail::text_valid(item.data))
                throw Error(ErrorCode::InvalidArgument, "Expected UTF-8 input");
            if (!request.prompt.isEmpty())
                request.prompt += '\n';
            auto text = QString::fromStdString(item.data);
            if (item.kind == h::Kind::text)
                request.prompt += text;
            else
                request.prompt += QString::fromUtf8(
                    QJsonDocument(
                        QJsonObject{{"kind", static_cast<int>(item.kind)}, {"mime", mime}, {"data", text}})
                        .toJson(QJsonDocument::Compact));
        }
    }
    return request;
}
} // namespace iiMultimodalAgent::agent
