#include <iiSDKCore/Runtime/Callbacks.h>
#include <thread>
#include <cassert>
#include <iiJson/Document.h>
#include <string>
#include <cstdint>
#include <memory>
#include <iiMultimodalAgent/agent/QuestionInbox.h>
#include <iiMultimodalAgent/agent/UserQuestions.h>

namespace iiMultimodalAgent::agent {
class QuestionInbox::Impl {
public:
    std::shared_ptr<PermissionRequests> broker;
    bool owned;
    ii::json::Array snapshot;
    std::string error;
    std::shared_ptr<void> subscription;
    explicit Impl(std::shared_ptr<PermissionRequests> value,bool own):broker(std::move(value)),owned(own) {
        if(!broker)throw Error(ErrorCode::InvalidArgument,"Question inbox requires a request channel");
    }
};
QuestionInbox::QuestionInbox(ii::runtime::EventLoop& events,PermissionRequestsOptions options )
    :QuestionInbox(events,std::make_shared<PermissionRequests>(options),true){}
QuestionInbox::QuestionInbox(ii::runtime::EventLoop& events,std::shared_ptr<PermissionRequests> broker )
    :QuestionInbox(events,std::move(broker),false){}
QuestionInbox::QuestionInbox(ii::runtime::EventLoop& events,std::shared_ptr<PermissionRequests> broker,bool owned )
    :callbacks(events),d(std::make_unique<Impl>(std::move(broker),owned)) {
    d->subscription=d->broker->observe(callbacks,[this](const std::string& id){requestChanged(id);});
    refresh();
}
QuestionInbox::~QuestionInbox(){d->subscription.reset();retired.publish();if(d->owned)d->broker->close();}
Hook QuestionInbox::hook() const {
    return [broker=d->broker](const HookInput& input,const CancellationToken& token) {
        HookResult result;
        if(input.kind!=HookKind::PermissionRequest||input.call.name!="AskUserQuestion")return result;
        const auto preview=input.context["permission_preview"].object();
        if(preview["_meta"].object()["source"]!="builtin.user-question")return result;
        ToolContext context{input.sessionId,input.runId,input.context["cwd"].text(),{},token};
        auto ticket=broker->begin(input.call,{PermissionBehavior::Ask,input.text,input.context["permission_suggestions"].array()},context,preview);
        result.permissionResponse=broker->wait(ticket,token);return result;
    };
}
ii::json::Array QuestionInbox::requests() const{return d->snapshot;}
QuestionInboxSnapshot QuestionInbox::requestSnapshot(const std::string& id) const {
    assert(owner==std::this_thread::get_id());
    for(int i=0;i<d->snapshot.size();++i){
        const auto row=d->snapshot[i].object();
        if(row.field("request_id").text()==id)return {i,row};
    }
    return {};
}
std::string QuestionInbox::errorString() const{return d->error;}
void QuestionInbox::error(std::string value){if(d->error!=value){d->error=std::move(value);errorChanged.publish();}}
namespace {
bool isQuestion(const ii::json::Object& row) {
    const auto request=row["request"].object();
    return request["tool_name"]=="AskUserQuestion"
        &&request["permission_preview"].object()["_meta"].object()["source"]=="builtin.user-question";
}
}
void QuestionInbox::requestChanged(const std::string& id) {
    assert(owner==std::this_thread::get_id());
    const ii::runtime::Observed<QuestionInbox> self(this);
    try {
        const auto current=d->broker->pendingRequest(id);
        int existing=-1;
        for(int i=0;i<d->snapshot.size();++i)if(d->snapshot[i].object()["request_id"]==id){existing=i;break;}
        if(!current||!isQuestion(*current)) {
            if(existing<0)return;
            d->snapshot.erase(d->snapshot.begin()+existing);
        } else if(existing>=0) {
            if(d->snapshot[existing]==*current)return;
            d->snapshot[existing]=*current;
        } else {
            const auto sequence=(*current)["sequence"].integer();int at=0;
            while(at<d->snapshot.size()&&d->snapshot[at].object()["sequence"].integer()<sequence)++at;
            d->snapshot.insert(d->snapshot.begin()+at,*current);
        }
        requestsChanged.publish();
        if(self)self->requestDelta.publish(id);
    }catch(const std::exception& failure){if(self)self->error(std::string(failure.what()));}
}
void QuestionInbox::refresh() {
    assert(owner==std::this_thread::get_id());
    const ii::runtime::Observed<QuestionInbox> self(this);
    try {
        ii::json::Array rows;std::int64_t cursor=0;
        do {
            const auto page=d->broker->pending(cursor,128,64*1024*1024);
            for(const auto& item:page["requests"].array()) {
                if(isQuestion(item.object()))rows.push_back(item);
            }
            cursor=page["next_cursor"].integer();
        }while(cursor>0);
        if(rows!=d->snapshot){d->snapshot=std::move(rows);requestsChanged.publish();}
        if(self)self->requestsReconciled.publish();
    }catch(const std::exception& failure){if(self)self->error(std::string(failure.what()));}
}
bool QuestionInbox::finish(const std::string& id,const ii::json::Object& answers,const ii::json::Object& annotations,const std::optional<std::string>& reason) {
    assert(owner==std::this_thread::get_id());
    const ii::runtime::Observed<QuestionInbox> self(this);
    try {
        const auto pending=d->broker->pendingRequest(id);
        if(!pending||!isQuestion(*pending))throw Error(ErrorCode::NotFound,"Question is no longer pending");
        ii::json::Object decision;
        if(reason)decision={{"behavior","deny"},{"message",reason->empty()?std::string("The user declined to answer"):*reason}};
        else {
            const auto request=(*pending)["request"].object();auto arguments=request["input"].object();
            arguments["answers"]=ii::json::Object(answers);
            if(!annotations.empty())arguments["annotations"]=ii::json::Object(annotations);
            const auto metadata=request["permission_preview"].object()["_meta"].object();
            auto tool=userQuestionTool({false,metadata["user_question"].object()["preview_format"].text("markdown")});
            ToolRegistry validation;validation.add(tool);validation.validateInput(tool.definition.name,arguments);
            ToolContext context;context.approvedToolPreview=metadata;tool.validate(arguments,context);
            decision={{"behavior","allow"},{"updatedInput",arguments}};
        }
        const auto response=d->broker->respond(id,decision);
        const bool accepted=response["accepted"].flag();
        requestChanged(id);if(!self)return accepted;
        if(!accepted)throw Error(ErrorCode::Cancelled,"Question is no longer pending");
        error({});return true;
    }catch(const std::exception& failure){if(self)self->error(std::string(failure.what()));return false;}
}
bool QuestionInbox::submit(const std::string& id,const ii::json::Object& answers,const ii::json::Object& annotations){return finish(id,answers,annotations,{});}
bool QuestionInbox::reject(const std::string& id,const std::string& reason){return finish(id,{},{},reason);}
void QuestionInbox::close(){assert(owner==std::this_thread::get_id());d->broker->close();refresh();}
}
