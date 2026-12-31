#include <AgentEndpoint.h>
#include <algorithm>
#include <iiSDKCore/Process/Process.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdint>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/HttpHook.h>
#include <chrono>
#include <cstring>

namespace iiMultimodalAgent::agent::detail {
namespace {
using Clock=std::chrono::steady_clock;
void require(bool value,const std::string& text,ErrorCode code=ErrorCode::InvalidArgument) {
    if(!value)throw Error(code,text);
}
std::vector<std::string> strings(const ii::json::Item& value,int maximum=128) {
    require(value.is_array()&&value.array().size()<=maximum,"Invalid HTTP hook policy array");
    std::vector<std::string> result;
    for(const auto& item:value.array()) {
        require(item.is_text()&&item.text().size()<=8192&&!item.text().contains('\0'),"Invalid HTTP hook policy string");
        result.push_back(item.text());
    }
    return result;
}
bool patternMatches(const std::string& url,const std::string& pattern) {
    auto expression=agent_text::literal(pattern);agent_text::substitute(expression,"\\*",".*");
    return agent_text::Pattern("\\A"+expression+"\\z",agent_text::dot_all).search(url).matched();
}
std::string headerValue(std::string value,const HttpHook& hook,const ii::process::Environment& environment) {
    static const agent_text::Pattern variables("\\$\\{([A-Z_][A-Z0-9_]*)\\}|\\$([A-Z_][A-Z0-9_]*)");
    std::string result;std::ptrdiff_t end=0;
    for(auto it=variables.scan(value);it.hasNext();) {
        const auto match=it.next();result+=value.substr(end,match.start()-end);
        const auto name=match.group(1).empty()?match.group(2):match.group(1);
        if(hook.allowedEnvVars.contains(name))result+=agent_text::lookup(environment,name);
        end=match.end();
        require(result.size()<=65536,"HTTP hook headers exceed limit",ErrorCode::ResourceLimit);
    }
    result+=value.substr(end);std::erase(result,'\r');std::erase(result,'\n');std::erase(result,'\0');
    require(result.size()<=65536,"HTTP hook headers exceed limit",ErrorCode::ResourceLimit);
    for(const auto ch:result)require((static_cast<unsigned char>(ch)>=0x20&&static_cast<unsigned char>(ch)!=0x7f)||ch=='\t',"Invalid HTTP hook header value");
    return result;
}
std::string firstEnvironment(const ii::process::Environment& env,const std::vector<std::string>& keys) {
    for(const auto& key:keys)if(!agent_text::lookup(env,key).empty())return agent_text::lookup(env,key);
    return {};
}
bool bypassProxy(const ii::core::Uri& url,const std::string& value) {
    if(value=="*")return true;
    auto host=ii::core::ascii_lower(url.host);if(host.contains(':'))host='['+host+']';
    const auto withPort=host+':'+std::to_string(agent_endpoint::port(url));
    for(const auto& item:agent_text::Pattern("[,\\s]+").tokens(ii::core::ascii_lower(value))) {
        if(item.contains(':')) {if(item==withPort)return true;}
        else if(item.starts_with('.')) {if(host==item.substr(1)||host.ends_with(item))return true;}
        else if(item==host)return true;
    }
    return false;
}
ii::network::HttpProxy proxyFor(const ii::core::Uri& url,const CommandHookOptions& options) {
    using enum ii::network::ProxyType;
    if(options.httpProxy) {
        const auto& proxy=*options.httpProxy;
        require(proxy.type==disabled || proxy.type==http || proxy.type==socks5 || proxy.type==socks5_hostname,
            "Invalid HTTP hook host proxy");
        return proxy;
    }
    auto value=firstEnvironment(options.environment,{"https_proxy","HTTPS_PROXY","http_proxy","HTTP_PROXY"});
    if(value.empty()||bypassProxy(url,firstEnvironment(options.environment,{"no_proxy","NO_PROXY"})))return {disabled};
    ii::network::HttpProxy result{http};
    const auto scheme=value.find("://");
    require(scheme!=value.npos && ii::core::ascii_lower(value.substr(0,scheme))=="http",
        "HTTP hook proxy requires HTTP transport",ErrorCode::RuntimeUnavailable);
    const auto begin=scheme+3;
    if(auto at=value.find('@',begin);at!=value.npos) {
        require(at<value.find_first_of("/?#",begin),"Invalid proxy credentials");
        const auto credentials=value.substr(begin,at-begin);
        const auto colon=credentials.find(':');
        auto user=ii::core::percent_decode(credentials.substr(0,colon));
        auto password=ii::core::percent_decode(colon==credentials.npos?"":credentials.substr(colon+1));
        require(user && password,"Invalid proxy credential encoding");
        result.username=*user;
        result.password=*password;
        value.erase(begin,at-begin+1);
    }
    const auto proxy=ii::core::parse_uri(value);
    require(proxy && proxy->scheme=="http" && !proxy->query && !proxy->fragment &&
        (proxy->path.empty() || proxy->path=="/"),"Invalid HTTP hook environment proxy");
    result.address="http://"+agent_endpoint::hostname(*proxy)+":"+std::to_string(proxy->port.value_or(80));
    return result;
}
}
void validateHttpHookSettings(const ii::json::Object& settings) {
    for(const auto& key:{"allowedHttpHookUrls","httpHookAllowedEnvVars"})if(settings.contains(key))strings(settings[key]);
}
HttpHook parseHttpHook(const ii::json::Object& object,const ii::json::Object& settings) {
    HttpHook hook;require(object["url"].is_text(),"HTTP hook requires a URL");hook.url=object["url"].text();
    const auto url=ii::core::parse_uri(hook.url);
    require(hook.url.size()<=8192 && url && (url->scheme=="http"||url->scheme=="https") && !url->fragment,"Invalid HTTP hook URL");
    if(settings.contains("allowedHttpHookUrls")) {
        const auto patterns=strings(settings["allowedHttpHookUrls"]);hook.permitted=false;
        for(const auto& pattern:patterns)hook.permitted|=patternMatches(hook.url,pattern);
    }
    if(object.contains("allowedEnvVars"))for(const auto& name:strings(object["allowedEnvVars"]))hook.allowedEnvVars.insert(name);
    if(settings.contains("httpHookAllowedEnvVars")) {
        const auto names=strings(settings["httpHookAllowedEnvVars"]);std::set<std::string> allowed(names.begin(),names.end());std::erase_if(hook.allowedEnvVars,[&](const auto& name){return !allowed.contains(name);});
    }
    if(object.contains("headers")) {
        require(object["headers"].is_object()&&object["headers"].object().size()<=128,"Invalid HTTP hook headers");
        static const agent_text::Pattern name("\\A[!#$%&'*+.^_`|~0-9A-Za-z-]+\\z");
        const auto headers=object["headers"].object();std::ptrdiff_t bytes=0;
        for(auto it=headers.begin();it!=headers.end();++it) {
            const auto key=ii::core::ascii_lower(it->first);
            require(it->first.size()<=128&&name.search(it->first).matched()&&it->second.is_text()&&!hook.headers.contains(key),"Invalid HTTP hook header");
            require(!std::set<std::string>{"host","content-length","transfer-encoding","connection","proxy-authorization","proxy-connection","upgrade","te","trailer"}.contains(key),"HTTP hook transport header is reserved");
            bytes+=key.size()+it->second.text().size();require(bytes<=65536,"HTTP hook headers exceed limit",ErrorCode::ResourceLimit);
            hook.headers.emplace(key,it->second.text());
        }
    }
    return hook;
}
bool blockedHookAddress(const ii::network::IpAddress& address) {
    if(auto v4=agent_endpoint::ipv4(address)) {
        const auto first=*v4>>24,second=(*v4>>16)&255;
        return first==0||first==10||(first==100&&second>=64&&second<=127)||(first==169&&second==254)
            ||(first==172&&second>=16&&second<=31)||(first==192&&second==168)||first>=224;
    }
    return address.is_unspecified() || address.is_multicast() || address.is_link_local() ||
        (address.bytes()[0]&0xfe)==0xfc;
}
HttpHookResult postHttpHook(const HttpHook& hook,const std::string& payload,const CommandHookOptions& options,
    int timeoutMs,const CancellationToken& token,const std::function<void()>& started) {
    token.throwIfCancelled();
    require(hook.permitted,"HTTP hook URL is not allowed",ErrorCode::Unauthorized);
    const auto deadline=Clock::now()+std::chrono::milliseconds(timeoutMs);
    const auto url=ii::core::parse_uri(hook.url);
    require(url && !url->fragment && (url->scheme=="https"||url->scheme=="http"),"Invalid HTTP hook URL");
    ii::network::HttpRequest request;
    request.method="POST"; request.url=hook.url; request.body=payload;
    request.version=ii::network::HttpVersion::http1_1;
    request.proxy=proxyFor(*url,options);
    request.maximum_bytes=options.maxOutputBytes;
    request.tls=options.httpSslConfiguration;
    request.headers={{"content-type","application/json"},{"accept","application/json"}};
    std::size_t bytes=0;
    for(const auto& [key,field]:hook.headers) {
        const auto value=headerValue(field,hook,options.environment);
        bytes+=key.size()+value.size();
        require(bytes<=65536,"HTTP hook headers exceed limit",ErrorCode::ResourceLimit);
        request.headers[key]=value;
    }
    std::optional<ii::network::IpAddress> address;
    if(request.proxy.type==ii::network::ProxyType::disabled)
        address=agent_endpoint::checked(*url,token,[](const auto& ip){return !blockedHookAddress(ip);});
    token.throwIfCancelled();
    request.timeout=std::chrono::ceil<std::chrono::milliseconds>(deadline-Clock::now());
    require(request.timeout.count()>0,"HTTP hook timed out",ErrorCode::Timeout);
    started();
    auto cancelled=[&]{return token.isCancelled();};
    auto reply=address ? ii::network::perform_http_to(std::move(request),*address,cancelled)
                       : ii::network::perform_http(std::move(request),cancelled);
    token.throwIfCancelled();
    require(!reply.too_large,"HTTP hook response exceeds byte limit",ErrorCode::ResourceLimit);
    require(!reply.timed_out && Clock::now()<deadline,"HTTP hook timed out",ErrorCode::Timeout);
    require(reply.status!=0 && reply.error.empty(),"HTTP hook network or TLS request failed",ErrorCode::RuntimeFailure);
    return {static_cast<int>(reply.status),std::move(reply.body)};
}
}
