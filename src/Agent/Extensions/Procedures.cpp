#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Time/Utc.h>
#include <string>
#include <vector>
#include <set>
#include <cstdint>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Procedures.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>

namespace iiMultimodalAgent::agent {
namespace {
using Clock=std::chrono::steady_clock;
std::string now(){return ii::core::iso_utc(ii::core::unix_millis(std::chrono::system_clock::now()));}
void require(bool value,const std::string& message,ErrorCode code=ErrorCode::InvalidArgument){if(!value)throw Error(code,message);}
bool terminal(const ii::json::Object& record){return std::set<std::string>{"completed","failed","cancelled","expired"}.contains(record["phase"].text());}
std::string actionName(ProcedureAction action){return action==ProcedureAction::Replace?"replace":action==ProcedureAction::Cancel?"cancel":"continue";}
ii::json::Object responseJson(const ProcedureResponse& response){
    ii::json::Object result{{"action",actionName(response.action)}};
    if(response.action==ProcedureAction::Replace)result["output"]=response.output;
    if(!response.reason.empty())result["reason"]=response.reason;
    return result;
}
ProcedureResponse parse(const ii::json::Object& value){
    for(auto it=value.begin();it!=value.end();++it)require(std::set<std::string>{"action","output","reason"}.contains(it->first),"Unknown procedure response field: "+it->first);
    const auto action=value["action"].text();require(std::set<std::string>{"continue","replace","cancel"}.contains(action),"Invalid procedure action");
    require(!value.contains("reason")||value["reason"].is_text(),"Procedure reason must be a string");
    require(action=="replace"?(value.contains("output")&&value["output"].is_object()):!value.contains("output"),"Only replace accepts an output object");
    return {action=="replace"?ProcedureAction::Replace:action=="cancel"?ProcedureAction::Cancel:ProcedureAction::Continue,value["output"].object(),value["reason"].text()};
}
void emitRecord(const EventCallback& callback,const ii::json::Object& record){
    if(!callback)return;
    try{callback({EventKind::Procedure,record["run_id"].text(),record["session_id"].text(),record["tool_call_id"].text(),{},record});}
    catch(...){throw Error(ErrorCode::ConsumerFailure,"Procedure event consumer threw an exception");}
}
}
struct Procedures::Impl {
    struct Entry {ii::json::Object record,response;Validator validator;Clock::time_point started,deadline;};
    ProcedureOptions options;ProcedureCallback callback;
    mutable std::mutex mutex;std::condition_variable changed;
    std::map<std::string,Entry> entries;std::uint64_t sequence=0;bool closed=false;
    void update(Entry& entry){entry.record["sequence"]=std::int64_t(++sequence);entry.record["updated_at"]=now();}
    std::int64_t bytes()const{std::int64_t total=0;for(const auto& [_,e]:entries)total+=ii::json::serialize(e.record).size()+ii::json::serialize(e.response).size();return total;}
    void trim(const std::string& keep={}){
        while(entries.size()>size_t(options.maxRecords)||bytes()>options.maxBytes){
            auto oldest=entries.end();for(auto it=entries.begin();it!=entries.end();++it)
                if(it->first!=keep&&terminal(it->second.record)&&(oldest==entries.end()||it->second.record["sequence"].integer()<oldest->second.record["sequence"].integer()))oldest=it;
            require(oldest!=entries.end(),"Procedure channel capacity exceeded",ErrorCode::ResourceLimit);entries.erase(oldest);
        }
    }
};
Procedures::Procedures(ProcedureOptions options,ProcedureCallback callback):d(std::make_shared<Impl>()){
    require(options.timeoutMs>=1&&options.timeoutMs<=3600000&&options.maxRecords>=8&&options.maxRecords<=65536
        &&options.maxRecordBytes>=1024&&options.maxRecordBytes<=32*1024*1024&&options.maxBytes>=options.maxRecordBytes&&options.maxBytes<=256*1024*1024,"Invalid procedure limits");
    for(const auto& kind:options.intercept)require(std::set<std::string>{"input","decision_input","decision","context","compaction","model","tool_validation","tool_preparation","permission","tool_execution","tool","completion"}.contains(kind),"Invalid intercepted procedure kind: "+kind);
    d->options=std::move(options);d->callback=std::move(callback);
}
Procedures::~Procedures(){close();}
ii::json::Object Procedures::begin(const std::string& kind,const ToolContext& context,const ii::json::Object& input){
    context.cancellation.throwIfCancelled();
    require(!kind.empty()&&kind.size()<=64&&!kind.contains('\0'),"Invalid procedure kind");
    std::lock_guard lock(d->mutex);require(!d->closed,"Procedure channel is closed",ErrorCode::ShuttingDown);
    const auto id=iiLocalLLM::detail::requestId();
    Impl::Entry entry;entry.started=Clock::now();entry.record={{"schema","iisacc.procedure/1"},{"procedure_id",id},{"kind",kind},{"phase","started"},
        {"session_id",context.sessionId},{"owner_session_id",context.procedureOwnerSessionId.empty()?context.sessionId:context.procedureOwnerSessionId},
        {"run_id",context.runId},{"parent_procedure_id",context.procedureId},{"tool_call_id",context.procedureToolCallId},
        {"turn",context.procedureTurn},{"agent_id",context.procedureAgentId},{"controllable",kind!="run"},{"input",input},{"created_at",now()}};
    require(ii::json::serialize(entry.record).size()+256<=d->options.maxRecordBytes,"Procedure input exceeds record limit",ErrorCode::ResourceLimit);
    d->update(entry);d->entries.emplace(id,std::move(entry));
    try{d->trim(id);}catch(...){d->entries.erase(id);throw;}
    return d->entries.at(id).record;
}
ii::json::Object Procedures::finish(const std::string& id,const ii::json::Object& output,Validator validator,const CancellationToken& token,const EventCallback& events){
    ii::json::Object returned;
    {std::lock_guard lock(d->mutex);auto& e=d->entries.at(id);
        require(e.record["phase"]=="started","Procedure already returned",ErrorCode::AlreadyExists);
        auto candidate=e.record;candidate["output"]=output;candidate["replaceable"]=bool(validator);
        require(ii::json::serialize(candidate).size()*2+256<=d->options.maxRecordBytes,"Procedure output exceeds record limit",ErrorCode::ResourceLimit);
        e.record=std::move(candidate);e.validator=std::move(validator);e.deadline=Clock::now()+std::chrono::milliseconds(d->options.timeoutMs);
        e.record["phase"]=std::ranges::contains(d->options.intercept, e.record["kind"].text())?"waiting":"returned";d->update(e);d->trim(id);returned=e.record;
    }
    emitRecord(events,returned);token.throwIfCancelled();
    if(d->callback&&returned["kind"]!="run") {
        ProcedureResponse response;
        try{response=d->callback(returned,token);}catch(const Error&){throw;}catch(...){throw Error(ErrorCode::ConsumerFailure,"Procedure return handler threw an exception");}
        // A response delivered from the event observer may already have won.
        bool pending;{std::lock_guard lock(d->mutex);pending=d->entries.at(id).response.empty();}
        if(pending){try{respond(id,responseJson(response));}catch(const Error& error){if(error.code()!=ErrorCode::AlreadyExists)throw;}}
    }
    ii::json::Object record,effective;
    {std::unique_lock lock(d->mutex);auto& e=d->entries.at(id);
        if(e.record["phase"]=="returned"&&e.response.empty())e.response={{"action","continue"}};
        while(e.response.empty()){
            token.throwIfCancelled();require(!d->closed,"Procedure channel closed while waiting",ErrorCode::Cancelled);
            require(Clock::now()<e.deadline,"Procedure return control timed out",ErrorCode::Timeout);
            d->changed.wait_for(lock,std::chrono::milliseconds(10));
        }
        token.throwIfCancelled();const auto response=parse(e.response);effective=response.action==ProcedureAction::Replace?response.output:output;
        e.record["action"]=actionName(response.action);e.record["effective_output"]=effective;e.record["reason"]=response.reason;
        e.record["phase"]=response.action==ProcedureAction::Cancel?"cancelled":"completed";
        e.record["duration_ms"]=std::int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-e.started).count());d->update(e);record=e.record;
        e.validator={};d->trim();
    }
    emitRecord(events,record);
    if(record["action"]=="cancel")throw Error(ErrorCode::Cancelled,record["reason"].text("Cancelled by host procedure control"));
    return effective;
}
ii::json::Object Procedures::respond(const std::string& id,const ii::json::Object& value,const std::string& owner){
    auto response=parse(value);const auto normalized=responseJson(response);Validator validate;
    {std::lock_guard lock(d->mutex);const auto it=d->entries.find(id);require(it!=d->entries.end(),"Procedure was not found",ErrorCode::NotFound);auto& e=it->second;
        require(owner.empty()||e.record["owner_session_id"]==owner,"Procedure belongs to another conversation",ErrorCode::NotFound);
        require(e.record["controllable"].flag(),"This procedure only reports the run outcome");
        if(!e.response.empty()){require(e.response==normalized,"Conflicting procedure response",ErrorCode::AlreadyExists);return {{"procedure_id",id},{"accepted",true},{"replayed",true}};}
        require(!terminal(e.record)&&e.record["phase"]!="started","Procedure is not accepting a return response",ErrorCode::AlreadyExists);
        require(!d->closed&&Clock::now()<e.deadline,"Procedure response expired",ErrorCode::Timeout);
        require(ii::json::serialize(normalized).size()<=d->options.maxRecordBytes/2,"Procedure response exceeds limit",ErrorCode::ResourceLimit);
        validate=e.validator;
    }
    if(response.action==ProcedureAction::Replace){require(bool(validate),"This procedure return cannot be replaced");validate(response.output);}
    {std::lock_guard lock(d->mutex);const auto found=d->entries.find(id);
        require(found!=d->entries.end(),"Procedure is no longer retained",ErrorCode::NotFound);auto& e=found->second;
        if(!e.response.empty()){require(e.response==normalized,"Conflicting procedure response",ErrorCode::AlreadyExists);return {{"procedure_id",id},{"accepted",true},{"replayed",true}};}
        require(!terminal(e.record)&&!d->closed&&Clock::now()<e.deadline,"Procedure response is no longer pending",ErrorCode::AlreadyExists);
        e.response=normalized;
        try{d->trim(id);}catch(...){e.response={};throw;}
        d->changed.notify_all();
    }
    return {{"procedure_id",id},{"accepted",true},{"replayed",false}};
}
ii::json::Object Procedures::list(const std::string& owner,std::int64_t after,int limit)const{
    require(after>=0&&limit>=1&&limit<=128,"Invalid procedure cursor or limit");
    std::lock_guard lock(d->mutex);std::vector<ii::json::Object> matches;
    for(const auto& [_,entry]:d->entries)if(entry.record["owner_session_id"]==owner&&entry.record["sequence"].integer()>after)matches.push_back(entry.record);
    std::sort(matches.begin(),matches.end(),[](const auto& a,const auto& b){return a["sequence"].integer()<b["sequence"].integer();});
    ii::json::Array records;std::int64_t cursor=after,bytes=256;for(const auto& record:matches){const auto size=ii::json::serialize(record).size()+1;if(records.size()>=limit||bytes+size>d->options.maxRecordBytes)break;records.push_back(record);bytes+=size;cursor=record["sequence"].integer();}
    return {{"schema","iisacc.procedure-list/1"},{"procedures",records},{"next_cursor",cursor},{"has_more",records.size()<matches.size()}};
}
void Procedures::fail(const std::string& id,const std::string& reason,bool cancelled,const EventCallback& events,ErrorCode code)noexcept{
    try{ii::json::Object record;{std::lock_guard lock(d->mutex);auto it=d->entries.find(id);if(it==d->entries.end()||terminal(it->second.record))return;
        auto& e=it->second;e.record["phase"]=code==ErrorCode::Timeout?"expired":cancelled?"cancelled":"failed";e.record["error"]=reason.substr(0,4096);e.record["error_code"]=iiLocalLLM::enumName(code);e.validator={};d->update(e);
        if(ii::json::serialize(e.record).size()+256>d->options.maxRecordBytes){e.record.erase("input");e.record.erase("output");e.record["payload_omitted"]=true;}
        while(ii::json::serialize(e.record).size()+256>d->options.maxRecordBytes&&!e.record["error"].text().empty())e.record["error"]=e.record["error"].text().substr(0,e.record["error"].text().size()/2);
        record=e.record;d->trim();d->changed.notify_all();}emitRecord(events,record);}catch(...){}
}
void Procedures::close(){std::lock_guard lock(d->mutex);d->closed=true;d->changed.notify_all();}
ProcedureScope::ProcedureScope(std::string kind,const ToolContext& context,ii::json::Object input,EventCallback events)
    :channel_(context.procedures),token_(context.cancellation),events_(std::move(events)){
    if(channel_){const auto record=channel_->begin(kind,context,input);id_=record["procedure_id"].text();try{emitRecord(events_,record);}catch(...){fail("Procedure observer failed");throw;}}
}
ProcedureScope::~ProcedureScope(){if(!ended_)fail("Procedure exited before its return was committed",token_.isCancelled());}
ii::json::Object ProcedureScope::returned(ii::json::Object output,Procedures::Validator validator){
    if(!channel_){ended_=true;return output;}
    try{auto effective=channel_->finish(id_,output,std::move(validator),token_,events_);ended_=true;return effective;}
    catch(const Error& error){fail(std::string(error.what()),error.code()==ErrorCode::Cancelled,error.code());throw;}
}
void ProcedureScope::fail(std::string reason,bool cancelled,ErrorCode code)noexcept{if(channel_)channel_->fail(id_,reason,cancelled,events_,cancelled?ErrorCode::Cancelled:code);ended_=true;}
}
