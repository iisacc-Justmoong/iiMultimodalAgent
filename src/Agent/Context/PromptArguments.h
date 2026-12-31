#pragma once
#include <string>
#include <vector>

#include <iiMultimodalAgent/agent/Types.h>
namespace iiMultimodalAgent::agent::detail {
// Shared non-executing argument tokenizer. It never expands environment values.
inline std::vector<std::string> splitPromptArguments(const std::string& text) {
    std::vector<std::string> result;std::string part;char quote{};bool escape=false,started=false;
    for(const auto c:text) {
        if(escape){part+=c;escape=false;started=true;}
        else if(c=='\\'&&quote!='\''){escape=true;started=true;}
        else if(quote != 0){if(c==quote)quote={};else part+=c;}
        else if(c=='\''||c=='"'){quote=c;started=true;}
        else if(std::string_view(" \t\r\n\v\f").contains(c)){if(started){result.push_back(part);part.clear();started=false;}}
        else{part+=c;started=true;}
    }
    if(quote != 0||escape)throw Error(ErrorCode::InvalidArgument,"Unclosed quote or escape in prompt arguments");
    if(started)result.push_back(part);return result;
}
}
