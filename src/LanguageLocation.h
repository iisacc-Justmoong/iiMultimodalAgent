#pragma once
#include <iiSDKCore/Core/Text/Uri.h>
#include <AgentText.h>

namespace agent_location {
/// Escape components without losing the URI path separators or drive prefix.
inline std::string uri(std::string path) {
#ifdef _WIN32
    std::ranges::replace(path,'\\','/');
    if(path.size()>1 && path[1]==':')path.insert(0,"/");
#endif
    std::string encoded="file://";
    for(const auto& part:ii::core::split_fields(path,'/')) {
        if(encoded.size()!=7 || !part.empty()) encoded+='/';
        encoded+=ii::core::percent_encode(part);
    }
    if(encoded.size()==7)encoded+='/';
#ifdef _WIN32
    if(encoded.size()>=12&&encoded.substr(9,3)=="%3A")encoded.replace(9,3,":");
#endif
    return encoded;
}
/// A remote authority, decoded NUL, fragment, query or network path can
/// never become a local workspace filename.
inline std::string path(std::string_view uri) {
    const auto parsed=ii::core::parse_uri(uri);
    if(!parsed||parsed->scheme!="file"||parsed->port||parsed->query||parsed->fragment||
        (!parsed->host.empty()&&parsed->host!="localhost"))return {};
    auto decoded=ii::core::percent_decode(parsed->path);
    if(!decoded||!decoded->starts_with('/')||decoded->starts_with("//"))return {};
#ifdef _WIN32
    if(decoded->size()<4||(*decoded)[2]!=':'||(*decoded)[3]!='/'||decoded->contains('\\'))return {};
    decoded->erase(0,1);
#endif
    return *decoded;
}
/// Protocol columns count UTF-16 code units. A supplementary scalar can be
/// selected at either edge only. The document has already passed UTF-8 checks.
inline bool boundary(std::string_view line,std::size_t column) {
    std::size_t units=0;
    if(column==0)return true;
    for(unsigned char c:line) {
        if((c&0xc0)==0x80)continue;
        units+=c>=0xf0?2:1;
        if(units>=column)return units==column;
    }
    return false;
}
}
