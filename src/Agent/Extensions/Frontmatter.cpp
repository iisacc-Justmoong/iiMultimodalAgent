#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <iiJson/Document.h>
#include <string>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/Frontmatter.h>
#include <yaml.h>
namespace iiMultimodalAgent::agent::detail {
namespace {
void require(bool ok,const std::string& message){if(!ok)throw Error(ErrorCode::ProtocolError,message);}
std::string decode(const std::string& bytes){std::string s=bytes;const bool decoderInvalid=!ii::core::valid_utf8(s);require(!decoderInvalid&&!s.contains('\0'),"Frontmatter must be valid UTF-8 without NUL");return s;}
struct Parser {
    yaml_parser_t value{};
    explicit Parser(const std::string& bytes){require(yaml_parser_initialize(&value),"Cannot create YAML parser");yaml_parser_set_input_string(&value,reinterpret_cast<const unsigned char*>(bytes.data()),size_t(bytes.size()));}
    ~Parser(){yaml_parser_delete(&value);}
};
}
FrontmatterDocument readFrontmatter(const std::string& bytes,const CancellationToken& token) {
    token.throwIfCancelled();auto body=decode(bytes.starts_with("\xEF\xBB\xBF")?bytes.substr(3):bytes);agent_text::substitute(body,"\r\n","\n");
    const auto opening=agent_text::Pattern("^---[ \\t]*\\n").search(body);
    if(!opening.matched())return {{},body};
    const auto start=opening.end(),end=agent_text::Pattern("(?m)^---[ \\t]*(?:\\n|$)").search(body,start).start();
    require(end>=0,"Unclosed frontmatter");const auto yaml=body.substr(start,end-start);require(yaml.size()<=16384,"Frontmatter exceeds 16 KiB");
    Parser events(yaml);int depth=0,count=0,documents=0;
    for(;;){
        token.throwIfCancelled();yaml_event_t event{};require(yaml_parser_parse(&events.value,&event),"Malformed YAML frontmatter");
        const auto type=event.type;yaml_event_delete(&event);
        if(type==YAML_DOCUMENT_START_EVENT)++documents;
        if(type==YAML_SEQUENCE_START_EVENT||type==YAML_MAPPING_START_EVENT)++depth;
        if(type==YAML_SEQUENCE_END_EVENT||type==YAML_MAPPING_END_EVENT)--depth;
        require(type!=YAML_ALIAS_EVENT&&documents<=1&&depth<=16&&++count<=4096,"YAML aliases, depth, event or document limit exceeded");
        if(type==YAML_STREAM_END_EVENT)break;
    }
    Parser parser(yaml);struct Document {yaml_document_t value{};~Document(){yaml_document_delete(&value);}} doc;
    require(yaml_parser_load(&parser.value,&doc.value),"Malformed YAML frontmatter");
    std::function<ii::json::Item(yaml_node_t*)> convert=[&](yaml_node_t* node)->ii::json::Item {
        token.throwIfCancelled();require(node,"Missing YAML node");
        if(node->type==YAML_SCALAR_NODE){
            const auto text=decode(std::string(reinterpret_cast<const char*>(node->data.scalar.value),std::ptrdiff_t(node->data.scalar.length)));
            if(node->data.scalar.style==YAML_PLAIN_SCALAR_STYLE&&(text.empty()||text=="~"||ii::core::ascii_lower(text).compare(ii::core::ascii_lower("null"))==0))return nullptr;
            return text;
        }
        if(node->type==YAML_SEQUENCE_NODE){ii::json::Array array;for(auto p=node->data.sequence.items.start;p!=node->data.sequence.items.top;++p)array.push_back(convert(yaml_document_get_node(&doc.value,*p)));return array;}
        require(node->type==YAML_MAPPING_NODE,"Invalid YAML node type");ii::json::Object object;
        for(auto p=node->data.mapping.pairs.start;p!=node->data.mapping.pairs.top;++p){
            const auto key=convert(yaml_document_get_node(&doc.value,p->key));require(key.is_text()&&!key.text().empty()&&key.text().size()<=128&&!object.contains(key.text()),"Invalid or duplicate YAML key");
            object[key.text()]=convert(yaml_document_get_node(&doc.value,p->value));
        }
        return object;
    };
    auto* root=yaml_document_get_root_node(&doc.value);const auto fields=root?convert(root):ii::json::Item(ii::json::Object{});require(fields.is_object(),"Frontmatter must be a mapping");
    const auto newline=body.find('\n',end);return {fields.object(),newline==std::string::npos?std::string():body.substr(newline+1)};
}
}
