#pragma once
#include <iiJson/Document.h>
#include <string>

#include <iiMultimodalAgent/Inference.h>

namespace iiMultimodalAgent::agent {
// Pure nbformat-4 transformation. File access, permissions, observed hashes and
// atomic persistence belong to the workspace tool that calls this function.
struct NotebookEditResult {
    std::string content;
    ii::json::Object metadata;
};
IIMULTIMODALAGENT_EXPORT void validateNotebookEditArguments(const ii::json::Object&);
IIMULTIMODALAGENT_EXPORT NotebookEditResult editNotebook(const std::string&,const ii::json::Object&,
    const CancellationToken& = {});
}
