#include <cctype>
#include <AgentEndpoint.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/WebContent.h>
#include <lexbor/html/html.h>
#include <lexbor/dom/interfaces/character_data.h>
#include <lexbor/encoding/encoding.h>
#include <memory>

namespace iiMultimodalAgent::agent::detail {
std::string webExcerpt(std::string value,int maximum) {
    if(value.size()>maximum){value=agent_text::prefix(value,maximum);}return value;
}
namespace {
void require(bool value,const char* message){if(!value)throw Error(ErrorCode::ResourceLimit,message);}
std::string decode(const std::string& bytes,const std::string& type,const CancellationToken& token) {
    static const agent_text::Pattern charset("charset\\s*=\\s*[\"']?([^;\\s\"']+)",agent_text::ignore_case);
    const auto match=charset.search(std::string(type));auto name=match.matched()?match.group(1):std::string("utf-8");
    const auto* begin=reinterpret_cast<const lxb_char_t*>(bytes.data());const auto* end=begin+bytes.size();
    const auto bom=lxb_encoding_bom_sniff(begin,size_t(bytes.size()));
    if(bom==LXB_ENCODING_DEFAULT&&!match.matched()&&ii::core::ascii_lower(type).starts_with("text/html")) {
        lxb_html_encoding_t scan{};require(lxb_html_encoding_init(&scan)==LXB_STATUS_OK,"Cannot initialize HTML encoding detector");
        size_t length=0;const auto* detected=lxb_html_encoding_prescan(&scan,begin,begin+std::min<std::ptrdiff_t>(bytes.size(),1024),&length);
        if(detected)name=std::string(reinterpret_cast<const char*>(detected),std::ptrdiff_t(length));lxb_html_encoding_destroy(&scan,false);
    }
    const auto* encoding=bom==LXB_ENCODING_DEFAULT?lxb_encoding_data_by_pre_name(reinterpret_cast<const lxb_char_t*>(name.data()),size_t(name.size())):lxb_encoding_data(bom);
    if(!encoding||encoding->encoding==LXB_ENCODING_REPLACEMENT)throw Error(ErrorCode::ProtocolError,"Unsupported web character encoding");
    if(bom==LXB_ENCODING_UTF_8)begin+=3;else if(bom==LXB_ENCODING_UTF_16BE||bom==LXB_ENCODING_UTF_16LE)begin+=2;
    lxb_codepoint_t buffer[4096],replacement=0xfffd;lxb_encoding_decode_t decoder;
    require(lxb_encoding_decode_init(&decoder,encoding,buffer,4096)==LXB_STATUS_OK,"Cannot initialize web decoder");
    lxb_encoding_decode_replace_set(&decoder,&replacement,1);std::string result;
    auto drain=[&]{char32_t points[4096];for(size_t i=0;i<decoder.buffer_used;++i)points[i]=buffer[i];result+=agent_text::utf8(points,std::ptrdiff_t(decoder.buffer_used));decoder.buffer_used=0;};
    while(begin<end){token.throwIfCancelled();const auto status=encoding->decode(&decoder,&begin,end);drain();
        require(status==LXB_STATUS_OK||status==LXB_STATUS_SMALL_BUFFER||status==LXB_STATUS_CONTINUE,"Cannot decode web response");}
    require(lxb_encoding_decode_finish(&decoder)==LXB_STATUS_OK,"Cannot finish web decoder");drain();return result;
}
std::string escaped(const std::string& value){std::string result;result.reserve(value.size());
    for(std::ptrdiff_t i=0;i<value.size();++i){const auto c=value[i];const bool intraword=c=='_'&&i>0&&i+1<value.size()
        &&std::isalnum(static_cast<unsigned char>(value[i-1]))&&std::isalnum(static_cast<unsigned char>(value[i+1]));
        if(std::string("\\`*_[]").contains(c)&&!intraword)result+='\\';result+=c;}return result;}
class Markdown {
    const std::string base;const int limit;const CancellationToken& token;int nodes=0;std::string output;
    void append(const std::string& text){if(output.size()<=limit)output+=webExcerpt(text,limit+1-int(output.size()));}
    void line(int count=2){int present=0;for(std::ptrdiff_t i=output.size();i>0&&output[i-1]=='\n';--i)++present;append(std::string(std::max(0,count-present),'\n'));}
    std::string attr(lxb_dom_node_t* node,const char* key){size_t size=0;const auto* text=lxb_dom_element_get_attribute(lxb_dom_interface_element(node),
        reinterpret_cast<const lxb_char_t*>(key),strlen(key),&size);return text?std::string(reinterpret_cast<const char*>(text),std::ptrdiff_t(size)):std::string();}
    std::string url(std::string value) {
        const auto source=ii::core::parse_uri(base);
        if(!source)return {};
        std::string result;
        if(value.starts_with("mailto:") && ii::core::percent_decode(value) && !value.contains(' '))result=value;
        else {
            auto target=agent_endpoint::resolve(*source,value);
            if(!target || (target->scheme!="http"&&target->scheme!="https"))return {};
            agent_endpoint::normalize(*target);
            result=agent_endpoint::encoded(*target);
        }
        agent_text::substitute(result,"(","%28");
        agent_text::substitute(result,")","%29");
        return result;
    }
    void children(lxb_dom_node_t* node,int depth,bool pre){for(auto* c=node->first_child;c&&output.size()<=limit;c=c->next)walk(c,depth+1,pre);}
    void walk(lxb_dom_node_t* node,int depth,bool pre=false) {
        token.throwIfCancelled();require(depth<=256&&++nodes<=200000,"Web HTML tree exceeds traversal limits");
        if(node->type==LXB_DOM_NODE_TYPE_TEXT){auto* data=lxb_dom_interface_character_data(node);std::string text=std::string(reinterpret_cast<const char*>(data->data.data),std::ptrdiff_t(data->data.length));
            if(!pre){text=agent_text::Pattern("[\\s\\x{00a0}]+").replace(text," ");text=escaped(text);if((output.empty()||agent_text::space(output.back()))&&text.starts_with(' '))text.erase(0,1);}append(text);return;}
        if(node->type!=LXB_DOM_NODE_TYPE_ELEMENT){children(node,depth,pre);return;}
        const auto tag=node->local_name;
        if(tag==LXB_TAG_SCRIPT||tag==LXB_TAG_STYLE||tag==LXB_TAG_HEAD||tag==LXB_TAG_TEMPLATE||tag==LXB_TAG_NOSCRIPT)return;
        if(lxb_dom_element_has_attribute(lxb_dom_interface_element(node),reinterpret_cast<const lxb_char_t*>("hidden"),6))return;
        const bool heading=tag>=LXB_TAG_H1&&tag<=LXB_TAG_H6;
        const bool block=heading||tag==LXB_TAG_P||tag==LXB_TAG_DIV||tag==LXB_TAG_SECTION||tag==LXB_TAG_ARTICLE||tag==LXB_TAG_UL||tag==LXB_TAG_OL||tag==LXB_TAG_TABLE||tag==LXB_TAG_BLOCKQUOTE;
        if(block)line();if(heading)append(std::string(int(tag-LXB_TAG_H1)+1,'#')+' ');
        if(tag==LXB_TAG_BR){line(1);return;}if(tag==LXB_TAG_HR){line();append("---");line();return;}
        if(tag==LXB_TAG_IMG){auto label=escaped(attr(node,"alt")),target=url(attr(node,"src"));if(!label.empty())append(target.empty()?label:"!["+label+"]("+target+")");return;}
        if(tag==LXB_TAG_LI){line(1);append("- ");}if(tag==LXB_TAG_TR)line(1);
        if(tag==LXB_TAG_TD||tag==LXB_TAG_TH)append(" | ");
        if(tag==LXB_TAG_PRE){line();append("````\n");children(node,depth,true);line(1);append("````");line();return;}
        const auto marker=(tag==LXB_TAG_STRONG||tag==LXB_TAG_B)?std::string("**"):(tag==LXB_TAG_EM||tag==LXB_TAG_I)?std::string("*"):
            tag==LXB_TAG_CODE&&!pre?std::string("`"):std::string();
        const auto link=tag==LXB_TAG_A?url(attr(node,"href")):std::string();
        if(!link.empty())append("[");append(marker);children(node,depth,pre);append(marker);
        if(!link.empty())append("]("+link+")");if(block)line();
    }
public:
    Markdown(std::string url,int maximum,const CancellationToken& t):base(std::move(url)),limit(maximum),token(t){}
    std::string convert(lxb_dom_node_t* root,bool& truncated){walk(root,0);truncated=output.size()>limit;return ii::core::trim_ascii(webExcerpt(output,limit));}
};
}
std::string webContent(const std::string& bytes,const std::string& type,const std::string& url,int maximum,bool& truncated,const CancellationToken& token) {
    const auto text=decode(bytes,type,token);if(!ii::core::ascii_lower(type).starts_with("text/html")&&!ii::core::ascii_lower(type).starts_with("application/xhtml+xml")){
        truncated=text.size()>maximum;return webExcerpt(text,maximum);}
    std::unique_ptr<lxb_html_parser_t,decltype(&lxb_html_parser_destroy)> parser(lxb_html_parser_create(),lxb_html_parser_destroy);
    require(parser&&lxb_html_parser_init(parser.get())==LXB_STATUS_OK,"Cannot initialize HTML parser");
    std::unique_ptr<lxb_html_document_t,decltype(&lxb_html_document_destroy)> document(lxb_html_parse_chunk_begin(parser.get()),lxb_html_document_destroy);
    require(bool(document),"Cannot allocate HTML document");const auto data=text;auto* tokenizer=lxb_html_parser_tokenizer(parser.get());
    struct Budget {int tokens=0;const CancellationToken& token;lxb_html_tokenizer_token_f next;void* context;};
    Budget budget{0,token,tokenizer->callback_token_done,tokenizer->callback_token_ctx};
    lxb_html_tokenizer_callback_token_done_set(tokenizer,[](lxb_html_tokenizer_t* tokenizer,lxb_html_token_t* htmlToken,void* state)->lxb_html_token_t* {
        auto& budget=*static_cast<Budget*>(state);
        if(++budget.tokens>200000||budget.token.isCancelled()||lxb_html_tokenizer_tree(tokenizer)->open_elements->length>256){
            lxb_html_tokenizer_status_set(tokenizer,LXB_STATUS_ERROR);return nullptr;}
        return budget.next(tokenizer,htmlToken,budget.context);
    },&budget);
    for(std::ptrdiff_t pos=0;pos<data.size();pos+=16384){token.throwIfCancelled();const auto status=lxb_html_parse_chunk_process(parser.get(),
        reinterpret_cast<const lxb_char_t*>(data.data()+pos),size_t(std::min<std::ptrdiff_t>(16384,data.size()-pos)));token.throwIfCancelled();
        require(status==LXB_STATUS_OK,"HTML parsing failed or exceeded its token limit");}
    require(lxb_html_parse_chunk_end(parser.get())==LXB_STATUS_OK,"Cannot finish HTML parser");
    return Markdown(url,maximum,token).convert(lxb_dom_interface_node(document->body),truncated);
}
}
