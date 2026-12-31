#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>
#include <iiMultimodalAgent/agent/AsyncHooks.h>
#include <map>
#include <mutex>
#include <condition_variable>
#include <algorithm>

namespace iiMultimodalAgent::agent {
namespace {thread_local const AsyncHookScope* completingScope=nullptr;}
class AsyncHookScope::Impl {
public:
    struct Record {ii::json::Object data;CancellationToken token;bool running=true;std::uint64_t sequence=0;};
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::map<std::string,Record> records;
    std::function<void(const ii::json::Object&)> completion;
    int maxRecords;
    std::uint64_t sequence=0;
    bool closed=false;
    Impl(std::function<void(const ii::json::Object&)> callback,int count):completion(std::move(callback)),maxRecords(count) {
        if(count<1||count>4096)throw Error(ErrorCode::InvalidArgument,"Invalid async hook record limit");
    }
};
AsyncHookScope::AsyncHookScope(std::function<void(const ii::json::Object&)> callback,int count):d(std::make_unique<Impl>(std::move(callback),count)) {}
AsyncHookScope::~AsyncHookScope(){try{close();}catch(...) {}}
void AsyncHookScope::attach(const std::string& id,const ii::json::Object& data,const CancellationToken& token) {
    std::lock_guard lock(d->mutex);token.throwIfCancelled();
    if(d->closed)throw Error(ErrorCode::ShuttingDown,"Async hook scope is closed");
    if(d->records.size()>=size_t(d->maxRecords)) {
        auto oldest=d->records.end();
        for(auto it=d->records.begin();it!=d->records.end();++it)
            if(!it->second.running&&(oldest==d->records.end()||it->second.sequence<oldest->second.sequence))oldest=it;
        if(oldest==d->records.end())throw Error(ErrorCode::QueueFull,"Async hook record capacity is full");
        d->records.erase(oldest);
    }
    auto value=data;value["hook_id"]=id;value["state"]="running";value["background"]=false;
    d->records.emplace(id,Impl::Record{value,token,true,++d->sequence});
}
void AsyncHookScope::background(const std::string& id,int timeout) {
    std::lock_guard lock(d->mutex);auto& record=d->records.at(id);record.token.throwIfCancelled();
    record.data["background"]=true;record.data["async_timeout_ms"]=timeout;
}
void AsyncHookScope::finish(const std::string& id,ii::json::Object result) {
    bool background=false,notify=false;ii::json::Object record;
    {
        std::lock_guard lock(d->mutex);auto& entry=d->records.at(id);record=entry.data;
        background=record["background"].flag();notify=background&&!d->closed&&!entry.token.isCancelled();
    }
    for(auto it=result.begin();it!=result.end();++it)record[it->first]=it->second;
    if(notify&&d->completion) {
        const auto previous=completingScope;completingScope=this;
        try {d->completion(record);record["delivery"]="accepted";}
        catch(const std::exception& error){record["delivery"]="failed";record["delivery_error"]=std::string(error.what()).substr(0,4096);}
        catch(...){record["delivery"]="failed";record["delivery_error"]="Unknown completion handler failure";}
        completingScope=previous;
    }
    // Raw process output is bounded during capture, but retained diagnostics
    // are smaller. Full model context was passed to the completion above.
    for(const auto& key:{"stdout","stderr"})if(record.contains(key))record[key]=record[key].text().substr(0,4096);
    if(record.contains("text"))record["text"]=record["text"].text().substr(0,65536);
    std::lock_guard lock(d->mutex);
    if(background){auto& entry=d->records.at(id);entry.data=std::move(record);entry.running=false;}
    else d->records.erase(id);
    d->changed.notify_all();
}
ii::json::Array AsyncHookScope::status(const std::string& session) const {
    std::lock_guard lock(d->mutex);std::vector<const Impl::Record*> selected;
    for(const auto& [_,record]:d->records)if(record.data["background"].flag()&&(session.empty()||record.data["session_id"]==session))selected.push_back(&record);
    std::sort(selected.begin(),selected.end(),[](const auto* a,const auto* b){return a->sequence<b->sequence;});
    ii::json::Array result;for(const auto* record:selected){auto value=record->data;value["cancel_requested"]=record->token.isCancelled();result.push_back(value);}return result;
}
ii::json::Array AsyncHookScope::takeCompleted(const std::string& session) {
    std::lock_guard lock(d->mutex);ii::json::Array result;
    for(auto it=d->records.begin();it!=d->records.end();) {
        if(!it->second.running&&it->second.data["background"].flag()&&(session.empty()||it->second.data["session_id"]==session)) {
            result.push_back(it->second.data);it=d->records.erase(it);
        } else ++it;
    }return result;
}
int AsyncHookScope::cancel(const std::string& id) {
    std::lock_guard lock(d->mutex);int count=0;
    if(!id.empty()&&!d->records.contains(id))throw Error(ErrorCode::NotFound,"Async hook not found in this scope");
    for(const auto& [key,record]:d->records)if(record.running&&(id.empty()||id==key)){record.token.cancel();++count;}return count;
}
void AsyncHookScope::close() {
    if(completingScope==this)throw Error(ErrorCode::InvalidArgument,"Cannot close async hook scope from its completion handler");
    std::unique_lock lock(d->mutex);d->closed=true;for(const auto& [_,record]:d->records)record.token.cancel();
    d->changed.wait(lock,[&]{return std::none_of(d->records.begin(),d->records.end(),[](const auto& item){return item.second.running;});});
}
}
