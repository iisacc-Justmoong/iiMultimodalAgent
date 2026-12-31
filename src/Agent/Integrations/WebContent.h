#pragma once

#include <string>

#include <iiMultimodalAgent/agent/Types.h>
namespace iiMultimodalAgent::agent::detail {
std::string webContent(const std::string&,const std::string& contentType,const std::string&,int maxCharacters,
    bool& truncated,const CancellationToken&);
std::string webExcerpt(std::string,int maxCharacters);
}
