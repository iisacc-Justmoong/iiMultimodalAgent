#include <iiSDKCore/Runtime/Callbacks.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Time/Utc.h>
#include <iiFileProviderNative.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdint>
#include <memory>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/PermissionRequests.h>
#include <iiMultimodalAgent/agent/PermissionResponses.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>

namespace iiMultimodalAgent::agent {
// Pending state and subscriptions share the broker mutex. Delivery only
// posts values. A UI callback never runs under that mutex or on a worker.
class PermissionNotifications final {
public:
    struct Receiver final {
        std::weak_ptr<void> lifetime;
        ii::runtime::EventLoop::Sender sender;
        std::function<void(const std::string&)> callback;
    };
    std::vector<std::weak_ptr<Receiver>> receivers;
    void changed(const std::string& id) {
        std::erase_if(receivers,[](const auto& receiver){return receiver.expired();});
        for (auto weak : receivers) {
            if(auto token=weak.lock(); token && !token->lifetime.expired()) {
                auto result=token->sender.post([weak,id] {
                    if(auto receiver=weak.lock();receiver && !receiver->lifetime.expired())
                        receiver->callback(id);
                });
                if(!result) token->sender.report_failure(std::make_exception_ptr(
                    std::runtime_error("Permission notification queue full")));
            }
        }
    }
};
namespace {
using Clock=std::chrono::steady_clock;
void require(bool value,const std::string& message,ErrorCode code=ErrorCode::InvalidArgument) {if(!value)throw Error(code,message);}
std::string encoded(const ii::json::Object& value) {
    // The codec can reject a single oversized string before the aggregate
    // broker limit is checked. Leave the request pending in either case.
    try { return ii::json::serialize(value); }
    catch(const std::invalid_argument& e){ throw Error(ErrorCode::ResourceLimit,e.what()); }
}
std::string now(){return ii::core::iso_utc(ii::core::unix_millis(std::chrono::system_clock::now()));}
bool validId(const std::string& value){return !value.empty()&&value.size()<=512&&!value.contains('\0');}
PermissionResponse responseFromJson(const ii::json::Object& object) {
    const auto behavior=object.field("behavior").text();require(behavior=="allow"||behavior=="deny","Invalid permission response behavior");
    const std::vector<std::string> keys=behavior=="allow"?std::vector<std::string>{"behavior","updatedInput","updatedPermissions","toolUseID","decisionClassification"}
        :std::vector<std::string>{"behavior","message","interrupt","toolUseID","decisionClassification"};
    for(auto i=object.begin();i!=object.end();++i)require(std::ranges::contains(keys,i->first),"Unknown permission response field: "+i->first);
    PermissionResponse result;result.behavior=behavior=="allow"?PermissionBehavior::Allow:PermissionBehavior::Deny;
    if(object.contains("updatedInput")) {
        require(object["updatedInput"].is_object(),"Permission updatedInput must be an object");
        // Reference SDK mobile replies use {} when they do not have the input.
        if(!object["updatedInput"].object().empty())result.updatedArguments=object["updatedInput"].object();
    }
    if(object.contains("updatedPermissions")){require(object["updatedPermissions"].is_array(),"Permission updates must be an array");result.updatedPermissions=object["updatedPermissions"].array();}
    if(object.contains("message")){require(object["message"].is_text(),"Permission message must be a string");result.message=object["message"].text();}
    if(object.contains("interrupt")){require(object["interrupt"].is_boolean(),"Permission interrupt must be boolean");result.interrupt=object["interrupt"].flag();}
    if(object.contains("toolUseID"))require(object["toolUseID"].is_text()&&validId(object["toolUseID"].text()),"Invalid permission toolUseID");
    if(object.contains("decisionClassification"))require(std::set<std::string>{"user_temporary","user_permanent","user_reject"}.contains(object["decisionClassification"].text()),"Invalid permission decision classification");
    detail::validatePermissionResponse(result);return result;
}
}
struct PermissionRequests::Entry {
    std::string channel,id;std::uint64_t sequence=0;std::int64_t bytes=0;
    Clock::time_point deadline;
    ii::json::Object request,resolution;
    std::optional<PermissionResponse> response;
};
struct PermissionRequests::Impl {
    struct History {ii::json::Object resolution;std::string fingerprint;};
    PermissionRequestsOptions options;
    std::string channel=iiLocalLLM::detail::requestId();
    std::mutex mutex;std::condition_variable changed;bool closed=false;
    PermissionNotifications notifications;
    std::uint64_t sequence=0;std::int64_t pendingBytes=0;
    std::map<std::string,std::shared_ptr<Entry>> pending;
    std::map<std::string,History> history;std::deque<std::string> order;
    explicit Impl(PermissionRequestsOptions value):options(value) {
        require(options.timeoutMs>=1&&options.timeoutMs<=3600000&&options.maxPending>=1&&options.maxPending<=1024
            &&options.maxHistory>=1&&options.maxHistory<=65536&&options.maxRequestBytes>=1024&&options.maxRequestBytes<=4*1024*1024
            &&options.maxPendingBytes>=options.maxRequestBytes&&options.maxPendingBytes<=64*1024*1024,"Invalid permission request limits");
    }
    bool finish(std::shared_ptr<Entry> entry,const PermissionResponse& response,const std::string& status,const std::string& source,
        const std::string& fingerprint={},const std::string& classification={}) {
        if(entry->response)return false;
        entry->response=response;
        entry->resolution={{"request_id",entry->id},{"session_id",entry->request["session_id"]},{"run_id",entry->request["run_id"]},
            {"tool_use_id",entry->request["request"].object()["tool_use_id"]},{"status",status},{"source",source},
            {"behavior",response.behavior==PermissionBehavior::Allow?"allow":"deny"},{"resolved_at",now()}};
        if(!classification.empty())entry->resolution["decision_classification"]=classification;
        pendingBytes-=entry->bytes;pending.erase(entry->id);history[entry->id]={entry->resolution,fingerprint};order.push_back(entry->id);
        while(order.size()>size_t(options.maxHistory)){history.erase(order.front());order.pop_front();}
        changed.notify_all();notifications.changed(entry->id);return true;
    }
    std::vector<std::shared_ptr<Entry>> entries() const {
        std::vector<std::shared_ptr<Entry>> out;
        out.reserve(pending.size());
        for(const auto& [id,entry] : pending) out.push_back(entry);
        return out;
    }
    void expire() {
        const auto time=Clock::now();const auto entries=this->entries();
        for(const auto& entry:entries)if(time>=entry->deadline)finish(entry,{PermissionBehavior::Deny,"Permission request timed out"},"expired","timeout");
    }
};
PermissionRequests::PermissionRequests(PermissionRequestsOptions options):d(std::make_shared<Impl>(options)){}
PermissionRequests::~PermissionRequests(){close();}
PermissionRequests::Ticket PermissionRequests::begin(const ToolCall& call,const PermissionDecision& decision,const ToolContext& context,const ii::json::Object& preview) {
    context.cancellation.throwIfCancelled();require(decision.behavior==PermissionBehavior::Ask,"Only Ask decisions can request permission");
    require(validId(context.sessionId)&&validId(call.id)&&validId(call.name)&&context.runId.size()<=512&&!context.runId.contains('\0'),"Invalid permission request identity");
    detail::validatePermissionUpdates(decision.suggestions);
    auto entry=std::make_shared<Entry>();entry->channel=d->channel;entry->id=iiLocalLLM::detail::requestId();
    ii::json::Object request{{"subtype","can_use_tool"},{"tool_name",call.name},{"tool_use_id",call.id},{"input",call.arguments},
        {"permission_suggestions",decision.suggestions},{"decision_reason",decision.reason}};
    if(!preview.empty())request["permission_preview"]=preview;
    entry->deadline=Clock::now()+std::chrono::milliseconds(d->options.timeoutMs);
    entry->request={{"schema","iisacc.permission-request/1"},{"request_id",entry->id},{"status","pending"},
        {"session_id",context.sessionId},{"run_id",context.runId},{"cwd",context.workingDirectory},
        {"created_at",now()},{"expires_at",ii::core::iso_utc(ii::core::unix_millis(std::chrono::system_clock::now())+d->options.timeoutMs)},
        {"request",request}};
    std::lock_guard lock(d->mutex);d->expire();require(!d->closed,"Permission channel is closed",ErrorCode::ShuttingDown);
    require(d->sequence<9007199254740991ULL,"Permission request sequence exhausted",ErrorCode::ResourceLimit);
    entry->sequence=++d->sequence;entry->request["sequence"]=double(entry->sequence);entry->bytes=encoded(entry->request).size();
    require(entry->bytes<=d->options.maxRequestBytes,"Permission request exceeds size limit",ErrorCode::ResourceLimit);
    require(d->pending.size()<d->options.maxPending&&d->pendingBytes+entry->bytes<=d->options.maxPendingBytes,"Permission request capacity reached",ErrorCode::QueueFull);
    d->pending.emplace(entry->id,entry);d->pendingBytes+=entry->bytes;
    d->notifications.changed(entry->id);
    Ticket ticket;ticket.request=entry->request;ticket.entry=std::move(entry);return ticket;
}
PermissionResponse PermissionRequests::wait(const Ticket& ticket,const CancellationToken& token,ii::json::Object* resolution) {
    require(ticket.entry&&ticket.entry->channel==d->channel,"Permission ticket belongs to another channel");
    std::unique_lock lock(d->mutex);
    for(;;) {
        if(token.isCancelled()) {
            d->finish(ticket.entry,{PermissionBehavior::Deny,"Permission request cancelled"},"cancelled","cancellation");
            if(resolution)*resolution=ticket.entry->resolution;
            throw Error(ErrorCode::Cancelled,"Permission request cancelled");
        }
        d->expire();
        if(ticket.entry->response){if(resolution)*resolution=ticket.entry->resolution;return *ticket.entry->response;}
        d->changed.wait_for(lock,std::chrono::milliseconds(10));
    }
}
ii::json::Object PermissionRequests::pending(std::int64_t after,int limit,int maxBytes) {
    require(after>=0&&after<=9007199254740991LL&&limit>=1&&limit<=128&&maxBytes>=1024&&maxBytes<=64*1024*1024,"Invalid permission request page");
    std::lock_guard lock(d->mutex);d->expire();auto entries=d->entries();
    std::sort(entries.begin(),entries.end(),[](const auto& a,const auto& b){return a->sequence<b->sequence;});
    ii::json::Array values;std::int64_t bytes=256;std::uint64_t cursor=after;bool more=false;
    for(const auto& entry:entries)if(entry->sequence>std::uint64_t(after)) {
        if(values.size()==limit||bytes+entry->bytes>maxBytes){require(!values.empty(),"Permission request exceeds response page size",ErrorCode::ResourceLimit);more=true;break;}
        values.push_back(entry->request);bytes+=entry->bytes;cursor=entry->sequence;
    }
    ii::json::Object result{{"requests",values},{"closed",d->closed},{"pending_count",d->pending.size()}};
    if(more)result["next_cursor"]=double(cursor);return result;
}
std::optional<ii::json::Object> PermissionRequests::pendingRequest(const std::string& id) {
    require(validId(id),"Invalid permission request ID");
    std::lock_guard lock(d->mutex);d->expire();
    const auto found=d->pending.find(id);
    if(found==d->pending.cend())return {};
    return found->second->request;
}
std::shared_ptr<void> PermissionRequests::observe(ii::runtime::CallbackScope& context,std::function<void(const std::string&)> callback) {
    require(bool(callback),"A notification callback is required");
    auto token=std::make_shared<PermissionNotifications::Receiver>(
        context.lifetime(), context.events.sender(), std::move(callback));
    std::lock_guard lock(d->mutex);
    std::erase_if(d->notifications.receivers,[](const auto& entry){return entry.expired();});
    d->notifications.receivers.emplace_back(token);
    return token;
}
ii::json::Object PermissionRequests::respond(const std::string& id,const ii::json::Object& object) {
    require(validId(id),"Invalid permission request ID");
    require(encoded(object).size()<=d->options.maxRequestBytes,"Permission response exceeds size limit",ErrorCode::ResourceLimit);
    const auto response=responseFromJson(object);const auto fingerprint=ii::core::decode_hex(iiFileProvider::native::sha256(encoded(object))).value();
    std::lock_guard lock(d->mutex);d->expire();const auto found=d->pending.find(id);
    if(found==d->pending.end()) {
        const auto previous=d->history.find(id);require(previous!=d->history.cend(),"Permission request was not found",ErrorCode::NotFound);
        auto result=previous->second.resolution;
        if(result["source"]=="client") {
            require(previous->second.fingerprint==fingerprint,"Permission request already has a different response",ErrorCode::AlreadyExists);
            result["accepted"]=true;result["replayed"]=true;
        } else {result["accepted"]=false;result["replayed"]=false;}
        return result;
    }
    const auto entry=found->second;
    if(object.contains("toolUseID"))require(object["toolUseID"]==entry->request["request"].object()["tool_use_id"],"Permission response toolUseID mismatch");
    d->finish(entry,response,"answered","client",fingerprint,object.field("decisionClassification").text());
    auto result=entry->resolution;result["accepted"]=true;result["replayed"]=false;return result;
}

bool PermissionRequests::settle(const Ticket& ticket,const PermissionResponse& response,const std::string& source) {
    require(ticket.entry&&ticket.entry->channel==d->channel,"Permission ticket belongs to another channel");detail::validatePermissionResponse(response);
    std::lock_guard lock(d->mutex);d->expire();return d->finish(ticket.entry,response,"answered",source);
}
void PermissionRequests::dismiss(const Ticket& ticket,const std::string& reason) {
    require(ticket.entry&&ticket.entry->channel==d->channel,"Permission ticket belongs to another channel");
    std::lock_guard lock(d->mutex);d->finish(ticket.entry,{PermissionBehavior::Deny,reason},"cancelled","cancellation");
}
void PermissionRequests::close() {
    std::lock_guard lock(d->mutex);d->closed=true;
    while(!d->pending.empty())d->finish(d->pending.begin()->second,{PermissionBehavior::Deny,"Permission channel closed"},"closed","channel");
}
}

