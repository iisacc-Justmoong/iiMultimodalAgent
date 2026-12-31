#pragma once
#include <iiJson/Document.h>
#include <string>

#include <iiMultimodalAgent/Inference.h>
namespace iiMultimodalAgent::agent::detail {
struct FrontmatterDocument { ii::json::Object fields; std::string body; };
// Bounded YAML mapping, no aliases or duplicate keys. Scalar spellings remain
// strings, except plain YAML null. Each consumer validates its own field types.
FrontmatterDocument readFrontmatter(const std::string&,const CancellationToken&);
}
