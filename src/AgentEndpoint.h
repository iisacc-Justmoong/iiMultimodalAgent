#pragma once
#include <iiSDKCore/Core/Text/Uri.h>
#include <iiNetwork/Address.h>
#include <iiNetwork/Http.h>
#include <iiMultimodalAgent/Inference.h>
#include <algorithm>
#include <optional>

namespace agent_endpoint {
using ii::core::Uri;
using ii::network::IpAddress;
using ii::network::AddressFamily;
inline std::string encoded(const Uri& url) {
    return url.origin()+url.target()+(url.fragment?"#"+*url.fragment:"");
}
inline std::string hostname(const Uri& url) {
    return url.host.contains(':')?"["+url.host+"]":url.host;
}
inline std::uint16_t port(const Uri& url) {
    return url.port.value_or(url.scheme=="https"?443:80);
}
/// Resolve a relative navigation without normalizing an encoded separator.
/// The caller separately decides whether to grant the new origin.
inline std::optional<Uri> resolve(const Uri& base,std::string_view location) {
    auto separator=location.find_first_of("/?#:");
    if(separator!=location.npos && location[separator]==':')
        return ii::core::parse_uri(location);
    if(location.starts_with("//"))return ii::core::parse_uri(base.scheme+":"+std::string(location));
    std::string next=base.origin();
    if(location.empty() || location.starts_with('#'))next+=base.target();
    else if(location.starts_with('?'))next+=base.path;
    else if(!location.starts_with('/')) {
        auto path=base.path;
        next+=path.empty()?"/":path.substr(0,path.rfind('/')+1);
    }
    return ii::core::parse_uri(next+std::string(location));
}
inline void normalize(Uri& url) {
    std::vector<std::string> parts;
    auto path=url.path;
    if(path.starts_with('/'))path.erase(0,1);
    for(auto& field:ii::core::split_fields(path,'/')) {
        if(field==".."){if(!parts.empty())parts.pop_back();}
        else if(field!=".")parts.push_back(std::move(field));
    }
    url.path="/"+ii::core::join_fields(parts,'/');
    if((path.ends_with("/.") || path.ends_with("/..")) && !url.path.ends_with('/'))url.path+='/';
}
/// IPv4 and mapped IPv6 must pass identical destination policies.
inline std::optional<std::uint32_t> ipv4(const IpAddress& address) {
    const auto& b=address.bytes();
    std::size_t offset=0;
    if(address.family()==AddressFamily::ipv6) {
        if(!std::all_of(b.begin(),b.begin()+10,[](auto c){return !c;}) || b[10]!=255 || b[11]!=255)return {};
        offset=12;
    }
    return (std::uint32_t(b[offset])<<24)|(std::uint32_t(b[offset+1])<<16)|
        (std::uint32_t(b[offset+2])<<8)|b[offset+3];
}
/// Called on a request worker. Reject the entire answer set when any address
/// is denied. Hand the selected literal to the private, direct HTTP exchange.
template<class Authorized>
IpAddress checked(const Uri& url,const iiMultimodalAgent::CancellationToken& token,Authorized permit) {
    using namespace iiMultimodalAgent;
    token.throwIfCancelled();
    const auto answers=ii::network::resolve_host(url.host,port(url));
    token.throwIfCancelled();
    if(!answers || answers->empty())throw Error(ErrorCode::RuntimeFailure,"Cannot resolve HTTP destination");
    auto chosen=answers->front().address;
    for(const auto& endpoint:*answers) {
        if(!permit(endpoint.address))throw Error(ErrorCode::Unauthorized,"HTTP destination is not permitted");
        if(chosen.family()!=AddressFamily::ipv4 && endpoint.address.family()==AddressFamily::ipv4)chosen=endpoint.address;
    }
    return chosen;
}
} // namespace agent_endpoint
