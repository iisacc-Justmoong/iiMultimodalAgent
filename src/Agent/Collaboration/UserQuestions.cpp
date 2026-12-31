#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <set>
#include <AgentText.h>
#include <iiMultimodalAgent/agent/UserQuestions.h>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool value,const std::string& message) {if(!value)throw Error(ErrorCode::InvalidArgument,message);}
ii::json::Object object(ii::json::Object properties,ii::json::Array required={}) {
    return {{"type","object"},{"additionalProperties",false},{"properties",properties},{"required",required}};
}
ii::json::Object string(int max,int min=0) {return {{"type","string"},{"minLength",min},{"maxLength",max}};}
ii::json::Object questionsSchema() {
    const auto option=object({{"label",string(512,1)},{"description",string(8192)},{"preview",string(32768)}},{"label","description"});
    const auto question=object({{"question",string(8192,1)},{"header",string(128,1)},
        {"options",ii::json::Object{{"type","array"},{"minItems",2},{"maxItems",4},{"items",option}}},
        {"multiSelect",ii::json::Object{{"type","boolean"},{"default",false}}}},{"question","header","options"});
    return {{"type","array"},{"minItems",1},{"maxItems",4},{"items",question}};
}
ii::json::Object answersSchema() {return {{"type","object"},{"maxProperties",4},{"additionalProperties",string(32768)}};}
ii::json::Object annotationsSchema() {return {{"type","object"},{"maxProperties",4},
    {"additionalProperties",object({{"preview",string(32768)},{"notes",string(32768)}})}};}
void noNul(const ii::json::Item& value) {
    if(value.is_text())require(!value.text().contains('\0'),"Question text cannot contain NUL");
    if(value.is_array())for(const auto& child:value.array())noNul(child);
    if(value.is_object()){const auto obj=value.object();for(auto i=obj.begin();i!=obj.end();++i){noNul(i->first);noNul(i->second);}}
}
ii::json::Object identity(ii::json::Object args) {args.erase("answers");args.erase("annotations");return args;}
void htmlFragment(const std::string& value) {
    // Reference-compatible intent check, deliberately not an HTML sanitizer.
    static const agent_text::Pattern forbidden("<\\s*(html|body|!doctype|script|style)\\b",agent_text::ignore_case);
    static const agent_text::Pattern tag("<[a-z][^>]*>",agent_text::ignore_case);
    require(!forbidden.search(value).matched()&&tag.search(value).matched(),
        "HTML preview must be a fragment with a tag, without document, script or style tags");
}
}
Tool userQuestionTool(UserQuestionOptions options) {
    require(options.previewFormat=="markdown"||options.previewFormat=="html","Unknown question preview format");
    Tool tool;tool.definition={"AskUserQuestion",
        "Ask the user 1 to 4 questions with 2 to 4 choices each. Use concise headers (12 characters recommended). "
        "The host also offers free text; do not add an Other choice. multiSelect permits multiple choices. "
        "Optional previews use "+options.previewFormat+". Only the host response may supply answers or annotations. "
        "An absent answer means that question was skipped.",
        object({{"questions",questionsSchema()},{"answers",answersSchema()},{"annotations",annotationsSchema()},
            {"metadata",object({{"source",string(512)}})}},{"questions"}),
        object({{"questions",questionsSchema()},{"answers",answersSchema()},{"annotations",annotationsSchema()}},{"questions","answers"}),
        true,true,false,options.deferred,{{"source","builtin.user-question"},{"requires_user_interaction",true},{"preview_format",options.previewFormat}}};
    tool.requiresPermission=true;
    tool.validate=[options](const ii::json::Object& args,const ToolContext& c) {
        require(!c.verificationAgent,"Verification agents cannot ask user questions");
        require(ii::json::serialize(args).size()<=262144,"Question payload exceeds 262144 bytes");noNul(args);
        std::set<std::string> questions;
        for(const auto& value:args["questions"].array()) {
            const auto q=value.object();const auto text=q["question"].text();
            require(!ii::core::trim_ascii(text).empty()&&!questions.contains(text),"Question text must be nonempty and unique");questions.insert(text);
            require(!ii::core::trim_ascii(q["header"].text()).empty(),"Question header must be nonempty");std::set<std::string> labels;
            for(const auto& item:q["options"].array()) {
                const auto option=item.object();const auto label=option["label"].text();
                require(!ii::core::trim_ascii(label).empty()&&!labels.contains(label),"Option labels must be nonempty and unique within a question");labels.insert(label);
                if(options.previewFormat=="html"&&option.contains("preview"))htmlFragment(option["preview"].text());
            }
        }
        const auto approved=c.approvedToolPreview["user_question"].object();
        if(approved.empty())require(!args.contains("answers")&&!args.contains("annotations"),"Only the host response may supply answers or annotations");
        else require(approved["input"]==identity(args)&&approved["preview_format"]==options.previewFormat,
            "A question response cannot change the reviewed questions or metadata");
        const auto answers=args["answers"].object(),annotations=args["annotations"].object();
        for(auto i=answers.begin();i!=answers.end();++i)require(questions.contains(i->first),"Answer refers to an unknown question");
        for(auto i=annotations.begin();i!=annotations.end();++i) {
            require(questions.contains(i->first),"Annotation refers to an unknown question");
            if(options.previewFormat=="html"&&i->second.object().contains("preview"))htmlFragment(i->second.object()["preview"].text());
        }
    };
    tool.execute=[](const ii::json::Object& args,const ToolContext& c) {
        c.cancellation.throwIfCancelled();ii::json::Object result{{"questions",args["questions"]},{"answers",args.field("answers").object()}};
        if(args.contains("annotations"))result["annotations"]=args["annotations"];
        return ToolResult{"User question response (missing answers were skipped):\n"+std::string(ii::json::serialize(result)),result};
    };
    tool.prepare=[definition=tool.definition,execute=tool.execute,options](const ii::json::Object& args,const ToolContext& c) {
        auto preview=definition;preview.metadata["user_question"]=ii::json::Object{{"schema","iisacc.user-question/1"},
            {"input",identity(args)},{"preview_format",options.previewFormat},{"free_text",true},{"partial_answers",true},
            {"response_field","updatedInput"},{"max_input_bytes",262144}};
        return PreparedTool{preview,[execute,args,c]{return execute(args,c);}};
    };
    return tool;
}
}
