#include <LanguageLocation.h>
#include <AgentProcess.h>
#include <format>
#include <algorithm>
#include <AgentText.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <string>
#include <map>
#include <cstdint>
#include <memory>
#include <iiMultimodalAgent/agent/LspProtocol.h>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#if defined(__unix__) || defined(__APPLE__)
#include <signal.h>
#endif

namespace iiMultimodalAgent::agent::detail {
namespace {
using Clock=std::chrono::steady_clock;
void require(bool ok,const std::string& message,ErrorCode code=ErrorCode::ProtocolError){if(!ok)throw Error(code,message);}
ii::json::Object position(int line,int character){return {{"line",line},{"character",character}};}
bool validPosition(const ii::json::Item& value){const auto p=value.object();for(const auto& key:{"line","character"})if(!p[key].is_number()||p[key].number()<0||p[key].number()>2147483647||p[key].number()!=p[key].int32())return false;return true;}
bool validRange(const ii::json::Item& value){const auto r=value.object();if(!validPosition(r["start"])||!validPosition(r["end"]))return false;const auto s=r["start"].object(),e=r["end"].object();return e["line"].int32()>s["line"].int32()||(e["line"]==s["line"]&&e["character"].int32()>=s["character"].int32());}
bool locationResult(const ii::json::Object& item){return (item["uri"].is_text()&&validRange(item["range"]))||(item["targetUri"].is_text()&&validRange(item["targetRange"])&&validRange(item["targetSelectionRange"]));}
bool callItem(const ii::json::Object& item){return item["name"].is_text()&&item["kind"].is_number()&&item["uri"].is_text()&&validRange(item["range"])&&validRange(item["selectionRange"]);}
void validateResult(const std::string& operation,const ii::json::Item& result,int depth=0){require(depth<=48,"LSP result nesting exceeds limit",ErrorCode::ResourceLimit);if(result.null())return;
    if(operation=="hover"){require(result.is_object()&&result.object().contains("contents"),"Invalid LSP hover result");return;}
    const bool location=operation=="goToDefinition"||operation=="goToImplementation";
    require(result.is_array()||(location&&result.is_object()),"Invalid LSP result type");const auto items=result.is_array()?result.array():ii::json::Array{result};
    for(const auto& value:items){require(value.is_object(),"Invalid LSP result item");const auto item=value.object();
        if(location||operation=="findReferences")require(locationResult(item),"Invalid LSP location");
        else if(operation=="prepareCallHierarchy")require(callItem(item),"Invalid LSP call hierarchy item");
        else if(operation=="incomingCalls"||operation=="outgoingCalls"){require(callItem(item[operation=="incomingCalls"?"from":"to"].object())&&item["fromRanges"].is_array(),"Invalid LSP call hierarchy result");for(const auto& range:item["fromRanges"].array())require(validRange(range),"Invalid LSP call range");}
        else {require(item["name"].is_text()&&item["kind"].is_number(),"Invalid LSP symbol");
            if(item.contains("location"))require(item["location"].is_object()&&item["location"].object()["uri"].is_text(),"Invalid LSP symbol location");
            else require(validRange(item["range"])&&validRange(item["selectionRange"]),"Invalid LSP symbol range");
            if(item.contains("children"))validateResult("documentSymbol",item["children"],depth+1);}
    }
}
struct RpcError {int code;std::string message;};
struct Document {std::string hash;int version;ii::json::Object end;};
struct Connection {
    LspServerOptions config;LspOptions limits;std::string root;CancellationToken stop;
    std::optional<ii::process::Process> process;std::string input,errors,pending;std::int64_t pid=0,nextId=0;
    ii::json::Object capabilities;std::map<std::string,Document> documents;std::map<std::string,ii::json::Object> diagnostics;int restartCount=0;
    std::function<void(const ii::json::Object&)> publish;
    void check(const CancellationToken& token,Clock::time_point deadline,bool stopping=false) {
        token.throwIfCancelled();if(!stopping)stop.throwIfCancelled();
        require(Clock::now()<deadline,"LSP request deadline exceeded",ErrorCode::Timeout);
    }
    void send(const ii::json::Object& value) {
        const auto bytes=ii::json::serialize(value);
        require(bytes.size()<=limits.maxMessageBytes,"LSP outgoing message exceeds limit",ErrorCode::ResourceLimit);
        const auto frame="Content-Length: "+std::to_string(bytes.size())+"\r\n\r\n"+bytes;
        require(process&&pending.size()+frame.size()<=2LL*limits.maxMessageBytes+8192,"LSP server input is unavailable",ErrorCode::ResourceLimit);
        pending+=frame;child::flush(*process,pending);
    }
    void notify(const std::string& method,const ii::json::Object& params={}){send({{"jsonrpc","2.0"},{"method",method},{"params",params}});}
    void read() {
        child::flush(*process,pending);
        child::tail(*process,errors,16384);
        auto block=child::receive(process->output());
        if(block.empty())std::this_thread::sleep_for(std::chrono::milliseconds(4));
        input+=block;
        require(input.size()<=limits.maxMessageBytes+8192LL+65536,"LSP incoming buffer exceeds limit",ErrorCode::ResourceLimit);
    }
    std::optional<ii::json::Object> frame() {
        const auto end=input.find("\r\n\r\n");require(end!=std::string::npos||input.size()<=8192,"LSP header exceeds limit",ErrorCode::ResourceLimit);
        if(end==std::string::npos)return {};require(end<=8192,"LSP header exceeds limit",ErrorCode::ResourceLimit);std::int64_t length=-1;
        for(auto header:ii::core::split_fields(input.substr(0,end), '\n')){
            header=ii::core::trim_ascii(header);const auto colon=header.find(':');require(colon!=std::string::npos&&colon>0,"Invalid LSP header");
            const auto name=ii::core::ascii_lower(ii::core::trim_ascii(header.substr(0,colon))),value=ii::core::trim_ascii(header.substr(colon+1));
            if(name=="content-length"){bool ok=false;const auto size=agent_text::decimal<std::int64_t>(value,&ok);require(length==-1&&ok&&size>0&&size<=limits.maxMessageBytes,"Invalid LSP Content-Length",ErrorCode::ResourceLimit);length=size;}
            if(name=="content-type"&&ii::core::ascii_lower(value).contains("charset="))require(ii::core::ascii_lower(value).ends_with("charset=utf-8")||ii::core::ascii_lower(value).ends_with("charset=utf8"),"Unsupported LSP content encoding");
        }
        require(length>0,"LSP Content-Length missing");if(input.size()<end+4+length)return {};
        const auto parsed=ii::json::read_document(input.substr(end+4,length)).value_or(ii::json::Item{});input.erase(0,end+4+length);
        require(parsed.is_object()&&parsed.object()["jsonrpc"]=="2.0","Invalid LSP JSON-RPC message");return parsed.object();
    }
    ii::json::Item setting(std::string section)const {ii::json::Item value=config.settings;for(const auto& part:ii::core::split_fields(section, '.',true))value=value.object().field(part);return value.missing()?ii::json::Item(nullptr):value;}
    bool handle(const ii::json::Object& message) {
        const auto method=message["method"].text();if(method.empty())return false;const auto params=message["params"].object();
        if(message.contains("id")) {
            ii::json::Object answer{{"jsonrpc","2.0"},{"id",message["id"]}};
            if(method=="workspace/configuration") {ii::json::Array values;const auto items=params["items"].array();require(items.size()<=128,"LSP configuration query exceeds limit");for(const auto& item:items)values.push_back(setting(item.object()["section"].text()));answer["result"]=values;}
            else if(method=="workspace/workspaceFolders")answer["result"]=ii::json::Array{ii::json::Object{{"uri",agent_location::uri(root)},{"name",root}}};
            else if(method=="window/workDoneProgress/create"||method=="window/showMessageRequest")answer["result"]=nullptr;
            else if(method=="workspace/applyEdit")answer["result"]=ii::json::Object{{"applied",false},{"failureReason","LSP analysis cannot apply workspace edits"}};
            else answer["error"]=ii::json::Object{{"code",-32601},{"message","Client method not supported"}};
            send(answer);
        } else if(method=="textDocument/publishDiagnostics") {
            const auto uri=params["uri"].text();auto document=documents.find(uri);
            if(document!=documents.cend()&&(!params.contains("version")||params["version"].int32(-1)==document->second.version)) {
                const auto items=params["diagnostics"].array();
                if(items.size()<=512&&ii::json::serialize(params).size()<=65536)diagnostics[uri]=params;
                update();
            }
        }
        return true;
    }
    ii::json::Item request(const std::string& method,const ii::json::Object& params,const CancellationToken& token,Clock::time_point deadline,bool stopping=false) {
        check(token,deadline,stopping);const auto id=++nextId;send({{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",params}});int messages=0;
        try{for(;;){check(token,deadline,stopping);read();while(auto value=frame()) {
            check(token,deadline,stopping);require(++messages<=8192,"LSP message flood",ErrorCode::ResourceLimit);
            if(handle(*value))continue;
            require(value->contains("id"),"LSP response id missing");if((*value)["id"]!=ii::json::Item(id))continue;
            require(value->contains("result")!=value->contains("error"),"Invalid LSP response result");
            if(value->contains("error")){const auto e=(*value)["error"].object();throw RpcError{e["code"].int32(),e["message"].text().substr(0,4096)};}
            return (*value)["result"];
        }require(!child::exit(*process),"LSP server exited",ErrorCode::RuntimeFailure);}}
        catch(...){try{notify("$/cancelRequest",{{"id",id}});child::flush(*process,pending);}catch(...){}throw;}
    }
    void update(std::string state="running",int restarts=-1) {
        if(restarts>=0)restartCount=restarts;
        ii::json::Array values;for(const auto& [_,value]:diagnostics)values.push_back(value);
        publish({{"name",config.name},{"state",state},{"pid",pid},{"open_documents",documents.size()},{"capabilities",capabilities},{"diagnostics",values},{"restarts",restartCount}});
    }
    void start(const CancellationToken& token,Clock::time_point deadline) {
        check(token,deadline);
        const auto startup=std::min(deadline,Clock::now()+std::chrono::milliseconds(limits.startupTimeoutMs));
        process.emplace(child::launch(config.command,config.arguments,root,&config.environment));check(token,startup);
        pid=process->id();update("starting");
        ii::json::Object textCapabilities;for(const auto& feature:{"definition","references","hover","documentSymbol","implementation","callHierarchy"})textCapabilities[feature]=ii::json::Object{{"dynamicRegistration",false}};
        textCapabilities["documentSymbol"]=ii::json::Object{{"dynamicRegistration",false},{"hierarchicalDocumentSymbolSupport",true}};
        textCapabilities["synchronization"]=ii::json::Object{{"dynamicRegistration",false},{"didSave",false}};
        textCapabilities["publishDiagnostics"]=ii::json::Object{{"versionSupport",true}};
        const auto result=request("initialize",{{"processId",child::parentId()},{"clientInfo",ii::json::Object{{"name","iiLocalLLM"},{"version","0.43.0"}}},
            {"rootUri",agent_location::uri(root)},{"rootPath",root},{"workspaceFolders",ii::json::Array{ii::json::Object{{"uri",agent_location::uri(root)},{"name",root}}}},
            {"initializationOptions",config.initializationOptions},{"capabilities",ii::json::Object{{"general",ii::json::Object{{"positionEncodings",ii::json::Array{"utf-16"}}}},{"textDocument",textCapabilities},
            {"workspace",ii::json::Object{{"configuration",true},{"workspaceFolders",true},{"symbol",ii::json::Object{{"dynamicRegistration",false}}},{"applyEdit",false}}},{"window",ii::json::Object{{"workDoneProgress",true}}}}}},token,startup);
        require(result.is_object()&&result.object()["capabilities"].is_object(),"LSP initialization capabilities missing");capabilities=result.object()["capabilities"].object();
        require(capabilities["positionEncoding"].text("utf-16")=="utf-16","LSP server must support UTF-16 positions",ErrorCode::RuntimeUnavailable);
        notify("initialized");notify("workspace/didChangeConfiguration",{{"settings",config.settings}});update();
    }
    void sync(const std::string& uri,const std::string& language,const std::string& text) {
        const auto hash=ii::core::decode_hex(iiFileProvider::native::sha256(text)).value();const auto found=documents.find(uri);if(found!=documents.cend()&&found->second.hash==hash)return;
        const int version=found==documents.cend()?1:found->second.version+1;const auto last=text.rfind('\n');const auto end=position(std::ranges::count(text,'\n'),ii::core::utf16_units(std::string_view(text).substr(last==std::string::npos?0:last+1)));
        if(found==documents.cend()) {
            if(documents.size()>=limits.maxDocuments){const auto old=documents.begin()->first;notify("textDocument/didClose",{{"textDocument",ii::json::Object{{"uri",old}}}});documents.erase(old);diagnostics.erase(old);}
            notify("textDocument/didOpen",{{"textDocument",ii::json::Object{{"uri",uri},{"languageId",language},{"version",version},{"text",text}}}});
        } else {
            const auto sync=capabilities["textDocumentSync"];const auto kind=sync.is_object()?sync.object()["change"].int32():sync.int32();
            if(kind==1||kind==2){ii::json::Object change{{"text",text}};if(kind==2)change["range"]=ii::json::Object{{"start",position(0,0)},{"end",found->second.end}};
                notify("textDocument/didChange",{{"textDocument",ii::json::Object{{"uri",uri},{"version",version}}},{"contentChanges",ii::json::Array{change}}});}
            else {notify("textDocument/didClose",{{"textDocument",ii::json::Object{{"uri",uri}}}});notify("textDocument/didOpen",{{"textDocument",ii::json::Object{{"uri",uri},{"languageId",language},{"version",version},{"text",text}}}});}
            diagnostics.erase(uri);
        }
        documents[uri]={hash,version,end};update();
    }
    ii::json::Item query(const std::string& operation,const std::string& file,const std::string& language,const std::string& text,int line,int character,const std::string& search,const CancellationToken& token,Clock::time_point deadline) {
        if(!process)start(token,deadline);check(token,deadline);
        const std::map<std::string,std::string> methods{{"goToDefinition","definition"},{"findReferences","references"},{"hover","hover"},{"documentSymbol","documentSymbol"},{"workspaceSymbol","workspaceSymbol"},{"goToImplementation","implementation"},
            {"prepareCallHierarchy","callHierarchy"},{"incomingCalls","callHierarchy"},{"outgoingCalls","callHierarchy"}};
        const auto feature=agent_text::lookup(methods,operation);const auto cap=capabilities[feature+"Provider"];require(cap.is_object()||cap.flag(),"LSP server does not support "+operation,ErrorCode::RuntimeUnavailable);
        const auto uri=agent_location::uri(file);sync(uri,language,text);std::string method="textDocument/"+(feature=="callHierarchy"?std::string("prepareCallHierarchy"):feature);
        ii::json::Object params{{"textDocument",ii::json::Object{{"uri",uri}}},{"position",position(line,character)}};
        if(operation=="findReferences")params["context"]=ii::json::Object{{"includeDeclaration",true}};
        if(operation=="documentSymbol")params.erase("position");if(operation=="workspaceSymbol"){method="workspace/symbol";params={{"query",search}};}
        auto call=[&](const std::string& name,const ii::json::Object& values){for(int attempt=0;;++attempt){try{return request(name,values,token,deadline);}catch(const RpcError& e){
            if(e.code!=-32801||attempt==3)throw Error(ErrorCode::RuntimeFailure,std::format("LSP error {}: {}",e.code,e.message));
            const auto retry=Clock::now()+std::chrono::milliseconds(500*(1<<attempt));while(Clock::now()<retry){check(token,deadline);std::this_thread::sleep_for(std::chrono::milliseconds(10));}}}};
        auto result=call(method,params);
        if(operation=="incomingCalls"||operation=="outgoingCalls") {
            validateResult("prepareCallHierarchy",result);
            require(result.null()||result.is_array(),"Invalid LSP call hierarchy preparation");const auto items=result.array();
            result=items.empty()?ii::json::Item(ii::json::Array{}):call("callHierarchy/"+operation,{{"item",items.front()}});
        }
        validateResult(operation,result);
        update();return result;
    }
    void idle(){if(!process)return;read();int count=0;while(auto item=frame()){require(++count<=1024,"LSP idle notification flood",ErrorCode::ResourceLimit);handle(*item);}require(!child::exit(*process),"LSP server exited",ErrorCode::RuntimeFailure);}
    void close(bool graceful)noexcept {
        if(!process)return;
        if(graceful)try{
            request("shutdown",{},CancellationToken{},Clock::now()+std::chrono::milliseconds(300),true);
            notify("exit");child::flush(*process,pending);
            (void)process->wait_for(std::chrono::milliseconds(200));
        }catch(...){}
        child::stop(*process,std::chrono::milliseconds(100));pending.clear();
        process.reset();pid=0;input.clear();errors.clear();documents.clear();diagnostics.clear();capabilities={};
    }
    ~Connection(){close(true);}
};
}
class LanguageServer::Impl {
public:
    struct Job {std::string operation,file,language,text,search;int line,character;CancellationToken token;Clock::time_point deadline;std::promise<ii::json::Item> result;};
    LspServerOptions config;LspOptions limits;std::string root;CancellationToken stop;
    mutable std::mutex mutex;std::mutex joining;std::condition_variable changed;std::deque<std::shared_ptr<Job>> jobs;ii::json::Object state;std::thread worker;
    Impl(LspServerOptions c,LspOptions l,std::string r):config(std::move(c)),limits(std::move(l)),root(std::move(r)) {
        state={{"name",config.name},{"state","stopped"},{"pid",0}};
        worker=std::thread([this]{Connection connection{config,limits,root,stop};connection.publish=[this](const ii::json::Object& value){std::lock_guard lock(mutex);state=value;};int restarts=0;
            for(;;){std::shared_ptr<Job> job;{std::unique_lock lock(mutex);changed.wait_for(lock,std::chrono::milliseconds(10),[&]{return stop.isCancelled()||!jobs.empty();});if(stop.isCancelled())break;
                if(!jobs.empty()){job=jobs.front();jobs.pop_front();}}
                try{if(job){require(restarts<=3,"LSP restart limit exceeded; close the session to retry",ErrorCode::ResourceLimit);
                        job->token.throwIfCancelled();auto result=connection.query(job->operation,job->file,job->language,job->text,job->line,job->character,job->search,job->token,job->deadline);job->result.set_value(std::move(result));}
                    else connection.idle();}
                catch(...){auto error=std::current_exception();bool cancelled=false;
                    try{std::rethrow_exception(error);}catch(const RpcError& e){error=std::make_exception_ptr(Error(ErrorCode::RuntimeFailure,std::format("LSP error {}: {}",e.code,e.message)));}
                    catch(const Error& e){cancelled=e.code()==ErrorCode::Cancelled;}catch(...){}
                    if(connection.process){if(!cancelled)++restarts;connection.close(false);}connection.update(cancelled?"stopped":"error",restarts);if(job)job->result.set_exception(error);}
            }
            connection.close(true);connection.update("stopped",restarts);
            std::deque<std::shared_ptr<Job>> pending;{std::lock_guard lock(mutex);pending.swap(jobs);}for(const auto& job:pending)job->result.set_exception(std::make_exception_ptr(Error(ErrorCode::Cancelled,"LSP session closed")));
        });
    }
    void close(){std::lock_guard join(joining);stop.cancel();changed.notify_all();if(worker.joinable())worker.join();}
    ~Impl(){close();}
};
LanguageServer::LanguageServer(LspServerOptions options,LspOptions limits,std::string root):d(std::make_unique<Impl>(std::move(options),std::move(limits),std::move(root))){}
LanguageServer::~LanguageServer()=default;
ii::json::Item LanguageServer::query(std::string op,std::string file,std::string language,std::string text,int line,int character,std::string search,const CancellationToken& token){
    auto job=std::make_shared<Impl::Job>();job->operation=std::move(op);job->file=std::move(file);job->language=std::move(language);job->text=std::move(text);job->line=line;job->character=character;job->search=std::move(search);job->token=CancellationToken::linkedTo(token);job->deadline=Clock::now()+std::chrono::milliseconds(d->limits.requestTimeoutMs);
    auto result=job->result.get_future();{std::lock_guard lock(d->mutex);d->stop.throwIfCancelled();token.throwIfCancelled();require(d->jobs.size()<size_t(d->limits.maxQueuedRequests),"LSP queue limit exceeded",ErrorCode::ResourceLimit);d->jobs.push_back(job);}d->changed.notify_all();
    while(result.wait_for(std::chrono::milliseconds(10))!=std::future_status::ready) {
        if(token.isCancelled()||d->stop.isCancelled()||Clock::now()>=job->deadline) {
            job->token.cancel();{std::lock_guard lock(d->mutex);auto found=std::find(d->jobs.begin(),d->jobs.end(),job);if(found!=d->jobs.end())d->jobs.erase(found);}
            token.throwIfCancelled();d->stop.throwIfCancelled();throw Error(ErrorCode::Timeout,"LSP request deadline exceeded");
        }
    }
    token.throwIfCancelled();return result.get();
}
ii::json::Object LanguageServer::snapshot()const{std::lock_guard lock(d->mutex);return d->state;}
void LanguageServer::close(){d->close();}
}
