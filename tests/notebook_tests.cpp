#include "ChildFixture.h"
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <memory>
#include <AgentFiles.h>
#include <RequestId.h>
#include "native_link.h"
#include <iiMultimodalAgent/agent/Tools.h>
#include <iiMultimodalAgent/agent/PermissionSettings.h>
#include <iiMultimodalAgent/agent/Notebook.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include "CTestSupport.h"
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void write(const std::string& path,const std::string& bytes){iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(f,fPathForIO)||agent_files::write(f,bytes)!=bytes.size())throw std::runtime_error("Fixture write failed");}
std::string read(const std::string& path){iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openRead(f,fPathForIO))throw std::runtime_error("Fixture read failed");return agent_files::read(f,f.size());}
ii::json::Object cell(std::string type,std::string id,std::string source){ii::json::Object result{{"cell_type",type},{"id",id},{"source",source},{"metadata",ii::json::Object{{"custom","preserved"}}}};
    if(type=="code"){result["outputs"]=ii::json::Array{ii::json::Object{{"output_type","stream"},{"name","stdout"},{"text","old output"}}};result["execution_count"]=9;}return result;}
struct Fixture {
    agent_ctest::Workspace root;std::string path=root.join("book.ipynb");
    std::shared_ptr<a::ToolRegistry> registry=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<a::RulePolicy> policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    a::ToolContext context{"owner","run",root.path(),root.join("artifacts")};
    Fixture(){a::registerWorkspaceTools(*registry,root.path());save({cell("code","first","print('old')"),cell("markdown","cell-0","# Existing")});}
    void save(ii::json::Array cells,int minor=5){write(path,ii::json::serialize(ii::json::Object{{"nbformat",4},{"nbformat_minor",minor},{"metadata",ii::json::Object{{"language_info",ii::json::Object{{"name","python"}}},{"custom",42}}},{"cells",cells}}).insert(1,"\n"));}
    ii::json::Object value()const{return ii::json::read_document(read(path)).value_or(ii::json::Item{}).object();}
    a::ToolResult call(std::string name,ii::json::Object args){return a::ToolRunner(registry,policy).run({"call",name,args},context);}
    a::ToolResult observe(){return call("Read",{{"path",path}});}
    a::ToolResult edit(ii::json::Object args){args["notebook_path"]=path;return call("NotebookEdit",args);}
};
class QuietModel:public a::Model {public:a::ModelReply generate(const a::ModelRequest&,const CancellationToken&,const TextCallback&)override{return {"DONE",{},{1,1}};}};
a::EngineOptions engineOptions(const std::string& state){a::EngineOptions result{.decision={.enabled=false}};result.sessionsDirectory=state;
    result.skills.enabled=false;result.projectContext.enabled=false;result.toolSearch.enabled=false;result.compaction.automatic=false;return result;}
}
class NotebookTests {
public:
 void replacementRequiresReadAndPreservesUnrelatedData(){
    Fixture f;const auto original=read(f.path);const ii::json::Item untouched=f.value()["cells"].array()[1];
    CTEST_CHECK(f.edit({{"cell_id","first"},{"new_source","print('new')"}}).isError);CTEST_COMPARE(read(f.path),original);
    CTEST_CHECK(!f.observe().isError);auto result=f.edit({{"cell_id","first"},{"new_source","print('new')"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
    const auto first=f.value()["cells"].array()[0].object();CTEST_COMPARE(first["source"].text(),"print('new')");
    CTEST_CHECK(first["execution_count"].null());CTEST_CHECK(first["outputs"].array().empty());CTEST_COMPARE(first["metadata"].object()["custom"].text(),"preserved");
    CTEST_COMPARE(f.value()["cells"].array()[1],untouched);CTEST_COMPARE(f.value()["metadata"].object()["custom"].int32(),42);
    CTEST_COMPARE(read(result.data["backup_path"].text()),original);CTEST_COMPARE(result.data["cell_id"].text(),"first");
    CTEST_CHECK(!f.edit({{"cell_id","first"},{"new_source","print('again')"}}).isError);
 }
 void actualCellIdPrecedesFallbackIndexAndInsertionIsAfter(){
    Fixture f;CTEST_CHECK(!f.observe().isError);auto result=f.edit({{"cell_id","cell-0"},{"new_source","# Target"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
    CTEST_COMPARE(f.value()["cells"].array()[0].object()["source"].text(),"print('old')");
    CTEST_COMPARE(f.value()["cells"].array()[1].object()["source"].text(),"# Target");CTEST_COMPARE(result.data["cell_type"].text(),"markdown");
    result=f.edit({{"cell_id","first"},{"new_source","value = 1"},{"cell_type","code"},{"edit_mode","insert"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
    auto inserted=f.value()["cells"].array()[1].object();CTEST_COMPARE(inserted["source"].text(),"value = 1");CTEST_CHECK(!inserted["id"].text().empty());
    CTEST_CHECK(inserted["outputs"].array().empty());CTEST_CHECK(inserted["execution_count"].null());
    result=f.edit({{"cell_id",inserted["id"]},{"new_source",""},{"edit_mode","delete"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(f.value()["cells"].array().size(),2);
 }
 void conversionProducesValidFieldsAndOldFormatsUseIndexSelectors(){
    Fixture f;CTEST_CHECK(!f.observe().isError);auto result=f.edit({{"cell_id","first"},{"new_source","# Text"},{"cell_type","markdown"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
    auto first=f.value()["cells"].array()[0].object();CTEST_CHECK(!first.contains("outputs"));CTEST_CHECK(!first.contains("execution_count"));
    first["attachments"]=ii::json::Object{{"inline.txt",ii::json::Object{{"text/plain","attachment"}}}};first.erase("id");f.save({first},4);CTEST_CHECK(!f.observe().isError);
    result=f.edit({{"cell_id","cell-0"},{"new_source","answer = 42"},{"cell_type","code"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
    first=f.value()["cells"].array()[0].object();CTEST_CHECK(!first.contains("attachments"));CTEST_CHECK(!first.contains("id"));CTEST_CHECK(first["execution_count"].null());CTEST_CHECK(first["outputs"].array().empty());
    result=f.edit({{"new_source","# First"},{"cell_type","markdown"},{"edit_mode","insert"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
    CTEST_COMPARE(f.value()["cells"].array()[0].object()["source"].text(),"# First");
 }
 void largeAttributionHasImmutableBeforeAndAfterFiles(){
    Fixture f;auto value=f.value();auto metadata=value["metadata"].object();metadata["large"]=std::string(40000,'x');value["metadata"]=metadata;
    write(f.path,ii::json::serialize(value));const auto before=read(f.path);CTEST_CHECK(!f.observe().isError);
    auto result=f.edit({{"cell_id","first"},{"new_source","x = 1"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
    CTEST_CHECK(!result.data["files_inlined"].flag());CTEST_CHECK(!result.data.contains("original_file"));CTEST_CHECK(!result.data.contains("updated_file"));
    const auto after=read(f.path);const auto snapshot=result.data["updated_file_path"].text();CTEST_COMPARE(read(snapshot),after);CTEST_COMPARE(read(result.data["backup_path"].text()),before);
    CTEST_CHECK(!f.edit({{"cell_id","first"},{"new_source","x = 2"}}).isError);CTEST_COMPARE(read(snapshot),after);
 }
 void invalidInputsAndDocumentsNeverWrite(){
    Fixture f;const auto original=read(f.path);CTEST_CHECK(!f.observe().isError);
    for(const ii::json::Object args:std::vector<ii::json::Object>{
        {{"new_source","x"}},{{"cell_id","first"}},{{"cell_id","first"},{"new_source",42}},
        {{"cell_id","first"},{"new_source","x"},{"extra",true}},{{"new_source","x"},{"edit_mode","insert"}},
        {{"cell_id","cell-2"},{"new_source","x"}},{{"cell_id","cell-18446744073709551616"},{"new_source","x"}},
        {{"cell_id","first"},{"new_source","x"},{"cell_type","raw"}},{{"cell_id","first"},{"new_source","x"},{"edit_mode","append"}}}){
        CTEST_CHECK(f.edit(args).isError);CTEST_COMPARE(read(f.path),original);
    }
    std::vector<std::string> documents{"[1,2]","{broken",std::string("\xff",1)};
    for(int kind=0;kind<9;++kind){auto value=f.value();auto cells=value["cells"].array();auto first=cells[0].object();
        switch(kind){case 0:value["nbformat"]=5;break;case 1:value["nbformat_minor"]=-1;break;
        case 2:value["metadata"]=1;break;case 3:first.erase("id");break;case 4:first["id"]="cell-0";break;
        case 5:first["id"]="invalid id";break;case 6:first["source"]=ii::json::Array{1};break;
        case 7:first["outputs"]=ii::json::Array{1};break;case 8:first.erase("execution_count");break;}
        cells[0]=first;value["cells"]=cells;documents.push_back(ii::json::serialize(value));}
    for(const auto& bytes:documents){write(f.path,bytes);f.observe();CTEST_CHECK(f.edit({{"cell_id","first"},{"new_source","x"}}).isError);CTEST_COMPARE(read(f.path),bytes);}
 }
 void rawCellsArraysAttachmentsAndFuturePayloadsArePreserved(){
    Fixture f;auto raw=cell("raw","raw","raw text");raw["source"]=ii::json::Array{"line one\n","line two"};
    raw["attachments"]=ii::json::Object{{"image",ii::json::Object{{"image/png","payload"}}}};
    const ii::json::Object future{{"cell_type","future-cell"},{"id","future"},{"payload",ii::json::Array{42,"unknown"}}};
    f.save({cell("code","first","x = 1"),raw,future},6);CTEST_CHECK(!f.observe().isError);
    CTEST_CHECK(!f.edit({{"cell_id","first"},{"new_source","x = 2"}}).isError);
    CTEST_COMPARE(f.value()["cells"].array()[1].object(),raw);CTEST_COMPARE(f.value()["cells"].array()[2].object(),future);
    CTEST_CHECK(f.edit({{"cell_id","future"},{"new_source",""},{"edit_mode","delete"}}).isError);
    const auto result=f.edit({{"cell_id","raw"},{"new_source","updated raw"}});CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());
    CTEST_COMPARE(result.data["cell_type"].text(),"raw");CTEST_COMPARE(f.value()["cells"].array()[1].object()["attachments"],raw["attachments"]);
 }
 void readsAreBoundToContentOwnerAndRevisions(){
    Fixture f;const ii::json::Object args{{"cell_id","first"},{"new_source","x"}};
    CTEST_CHECK(!f.call("Read",{{"path",f.path},{"limit",1}}).isError);CTEST_CHECK(f.edit(args).isError);
    CTEST_CHECK(!f.observe().isError);const auto original=read(f.path);write(f.path,original+" ");CTEST_CHECK(f.edit(args).isError);
    CTEST_CHECK(!f.observe().isError);f.context.sessionId="other";CTEST_CHECK(f.edit(args).isError);
    f.context.sessionId="owner";++f.context.contextRevision;CTEST_CHECK(f.edit(args).isError);
    CTEST_CHECK(!f.observe().isError);++f.context.workspaceRevision;CTEST_CHECK(f.edit(args).isError);
    CTEST_CHECK(!f.observe().isError);CTEST_CHECK(!f.edit(args).isError);
 }
 void permissionAliasesUseTheNotebookPathAndCanonicalTarget(){
    Fixture f;CTEST_CHECK(!f.observe().isError);a::PermissionSettingsOptions settings;settings.workingDirectory=f.root.path();
    settings.fallbackMode=a::PermissionMode::Bypass;settings.inlineSettings={{"permissions",ii::json::Object{{"deny",ii::json::Array{"Edit(book.ipynb)"}}}}};
    const a::ToolCall call{"edit","NotebookEdit",{{"notebook_path",f.path},{"cell_id","first"},{"new_source","x"}}};
    auto policy=std::make_shared<a::SettingsPermissionPolicy>(settings);CTEST_CHECK(a::ToolRunner(f.registry,policy).run(call,f.context).isError);
    settings.fallbackMode=a::PermissionMode::DontAsk;settings.inlineSettings={{"permissions",ii::json::Object{{"allow",ii::json::Array{"NotebookEdit(book.ipynb)"}}}}};
    policy=std::make_shared<a::SettingsPermissionPolicy>(settings);const auto allowed=a::ToolRunner(f.registry,policy).run(call,f.context);
    CTEST_CHECK_MESSAGE(!allowed.isError,(allowed.text+std::string(ii::json::serialize(allowed.data))).c_str());
    auto plan=std::make_shared<a::RulePolicy>(a::PermissionMode::Plan);CTEST_CHECK(a::ToolRunner(f.registry,plan).run(call,f.context).isError);
    auto accept=std::make_shared<a::RulePolicy>(a::PermissionMode::AcceptEdits);CTEST_CHECK(!a::ToolRunner(f.registry,accept).run(call,f.context).isError);
    const auto second=f.root.join("second.ipynb"),link=f.root.join("alias.ipynb");write(second,read(f.path));CTEST_CHECK(createNativeTestLink(f.path,link));
    auto args=call.arguments;args["notebook_path"]=link;const auto prepared=f.registry->get("NotebookEdit").prepare(args,f.context);
    CTEST_CHECK(removeNativeTestLink(link));CTEST_CHECK(createNativeTestLink(second,link));CTEST_THROWS(Error,prepared.execute());
    f.context.protectedPaths.push_back(f.path);CTEST_CHECK(f.edit({{"cell_id","first"},{"new_source","private"}}).isError);
 }
 void boundsCancellationAndFailedArtifactsLeaveOriginalIntact(){
    Fixture f;CTEST_CHECK(!f.observe().isError);const auto original=read(f.path);
    CTEST_CHECK(f.edit({{"cell_id","first"},{"new_source",std::string(1024*1024,'x')}}).isError);CTEST_COMPARE(read(f.path),original);
    const ii::json::Object args{{"notebook_path",f.path},{"cell_id","first"},{"new_source","x"}};
    CancellationToken cancelled;cancelled.cancel();CTEST_THROWS(Error,a::editNotebook(original,args,cancelled));
    CTEST_THROWS(Error,a::editNotebook(std::string(1024*1024+1,' '),args));
    write(f.context.artifactsDirectory,"not a directory");CTEST_CHECK(f.edit(args).isError);CTEST_COMPARE(read(f.path),original);
 }
 void directControlsKeepTranscriptAndExpireObservationsAfterCompaction(){
    Fixture f;const auto options=engineOptions(f.root.join("state"));a::Engine engine(std::make_shared<QuietModel>(),f.registry,f.policy,options);
    CTEST_CHECK(engine.notebookToolsEnabled());const auto id=engine.createSession("fixture",f.root.path()).id;
    const ii::json::Object args{{"notebook_path","book.ipynb"},{"cell_id","first"},{"new_source","x = 1"}};
    CTEST_CHECK(engine.runNotebookTool(id,"NotebookEdit",args).isError);
    CTEST_CHECK(!engine.runNotebookTool(id,"Read",{{"notebook_path","book.ipynb"}}).isError);
    CTEST_CHECK(!engine.runNotebookTool(id,"NotebookEdit",args).isError);CTEST_CHECK(engine.session(id).messages.empty());
    a::SessionStore store(options.sessionsDirectory);
    {auto lease=store.acquire(id);CTEST_THROWS(Error,engine.runNotebookTool(id,"Read",{{"notebook_path","book.ipynb"}}));
        lease->append({"u1",a::MessageRole::User,"old request"});lease->append({"a1",a::MessageRole::Assistant,"old answer"});lease->append({"u2",a::MessageRole::User,"new request"});
        a::Compaction checkpoint;checkpoint.id=iiLocalLLM::detail::requestId();checkpoint.atMessageId="u2";checkpoint.throughMessageId="a1";
        checkpoint.summary="old request answered";checkpoint.inputTokensBefore=100;checkpoint.inputTokensAfter=10;lease->compact(checkpoint);}
    CTEST_CHECK(engine.runNotebookTool(id,"NotebookEdit",args).isError);
    CTEST_CHECK(!engine.runNotebookTool(id,"Read",{{"notebook_path","book.ipynb"}}).isError);
    CTEST_CHECK(!engine.runNotebookTool(id,"NotebookEdit",args).isError);CTEST_COMPARE(engine.session(id).messages.size(),3);
    CTEST_THROWS(Error,engine.runNotebookTool(id,"Read",{{"notebook_path","book.ipynb"},{"extra",1}}));
    CTEST_THROWS(Error,engine.runNotebookTool(id,"Read",{{"notebook_path","ordinary.txt"}}));
 }
 void modelBatchReadsBeforeEditingAndNativeControlsFollowWorktrees(){
    class Model:public a::Model {public:int calls=0;a::ModelReply generate(const a::ModelRequest&,const CancellationToken&,const TextCallback&)override{
        if(calls++==0)return {{},{{"read","Read",{{"path","book.ipynb"}}},{"edit","NotebookEdit",{{"notebook_path","book.ipynb"},{"cell_id","first"},{"new_source","batch = 42"}}}},{1,1}};
        return {"DONE",{},{1,1}};}};
    Fixture f;auto git=[&](std::vector<std::string> args){args.insert(args.begin(),f.root.path());args.insert(args.begin(),"-C");return agent_ctest::run("git",args).code;};
    CTEST_COMPARE(git({"init","-q"}),0);CTEST_COMPARE(git({"add","book.ipynb"}),0);
    CTEST_COMPARE(git({"-c","user.name=Fixture","-c","user.email=fixture@example.invalid","commit","-qm","fixture"}),0);
    auto options=engineOptions(f.root.join("state"));options.worktrees.enabled=true;options.worktrees.fetchMissingBase=false;options.worktrees.directory=f.root.join("worktrees");
    a::Engine engine(std::make_shared<Model>(),f.registry,f.policy,options);const auto id=engine.createSession("fixture",f.root.path()).id;
    const auto run=engine.run({id,"Edit the notebook"}).result.get();CTEST_CHECK_MESSAGE(run.status==a::RunStatus::Completed,(run.errorMessage).c_str());
    for(const auto& message:engine.session(id).messages)if(message.role==a::MessageRole::Tool)CTEST_CHECK_MESSAGE(!message.isError,(message.text).c_str());
    CTEST_COMPARE(f.value()["cells"].array()[0].object()["source"].text(),"batch = 42");const auto original=read(f.path);
    const auto entered=engine.runWorktreeTool(id,"EnterWorktree",{{"name","notebook"}});CTEST_CHECK_MESSAGE(!entered.isError,(entered.text).c_str());
    const auto path=entered.data["worktreePath"].text();
    CTEST_CHECK(!engine.runNotebookTool(id,"Read",{{"notebook_path","book.ipynb"}}).isError);
    auto edited=engine.runNotebookTool(id,"NotebookEdit",{{"notebook_path","book.ipynb"},{"cell_id","first"},{"new_source","isolated = 1"}});CTEST_CHECK_MESSAGE(!edited.isError,(edited.text).c_str());
    CTEST_COMPARE(edited.data["notebook_path"].text(),path+"/book.ipynb");CTEST_COMPARE(read(f.path),original);
    CTEST_CHECK(engine.runNotebookTool(id,"Read",{{"notebook_path",f.path}}).isError);
    CTEST_CHECK(!engine.runWorktreeTool(id,"ExitWorktree",{{"action","keep"}}).isError);
    CTEST_CHECK(engine.runNotebookTool(id,"NotebookEdit",{{"notebook_path","book.ipynb"},{"cell_id","first"},{"new_source","stale"}}).isError);
 }
 void apiAndMcpExposeOwnedNativeNotebookOperations(){
    Fixture f;agent_ctest::Workspace state;auto model=std::make_shared<QuietModel>();a::ApiOptions options{.engine={.decision={.enabled=false}}};options.engine=engineOptions({});options.workingDirectory=f.root.path();
    options.stateDirectory=state.join("api");options.clientTokens={{"society",std::string(48,'a')},{"dreamscapes",std::string(48,'b')}};
    a::Api api(model,f.registry,f.policy,options);auto call=[&](std::string method,ii::json::Object params={},std::string token=std::string(48,'a')){return api.dispatch(method,params,token).result.get().object();};
    CTEST_CHECK(call("agent.info")["notebooks_enabled"].flag());const auto id=call("agent.sessions.create",{{"model","fixture"}})["session_id"].text();
    const ii::json::Object observe{{"session_id",id},{"notebook_path","book.ipynb"}};
    ii::json::Object edit=observe;edit["cell_id"]="first";edit["new_source"]="api = 1";
    CTEST_CHECK(call("agent.notebooks.edit",edit)["is_error"].flag());CTEST_CHECK(!call("agent.notebooks.read",observe)["is_error"].flag());
    CTEST_CHECK(!call("agent.notebooks.edit",edit)["is_error"].flag());CTEST_THROWS(Error,call("agent.notebooks.edit",edit,std::string(48,'b')));
    CTEST_COMPARE(call("agent.sessions.get",{{"session_id",id}})["message_count"].int32(),0);
    a::McpServerOptions standalone;standalone.workingDirectory=f.root.path();CTEST_CHECK(a::mcpServerOptions(f.registry,f.policy,standalone).experimentalCapabilities.contains("iisacc/notebooks"));
    auto host=std::make_shared<a::Engine>(model,f.registry,f.policy,engineOptions(state.join("mcp")));
    a::McpServerOptions mo;mo.engine=host;mo.model="fixture";mo.workingDirectory=f.root.path();
    mcp::ServerSession server(a::mcpServerOptions(f.registry,f.policy,mo));
    auto rpc=[&](int id,std::string method,ii::json::Object params){server.receive(ii::json::Object{{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",params}});
        for(int i=0;i<400;++i)for(const auto& value:server.takeMessages(10))if(value.object()["id"]==id)return value.object();throw std::runtime_error("MCP timeout");};
    const auto init=rpc(1,"initialize",{{"protocolVersion","2025-11-25"},{"capabilities",ii::json::Object{}},{"clientInfo",ii::json::Object{{"name","test"},{"version","1"}}}});
    CTEST_CHECK(ii::json::serialize(init).contains("iisacc/notebooks"));server.receive(ii::json::Object{{"jsonrpc","2.0"},{"method","notifications/initialized"}});
    edit.erase("session_id");CTEST_CHECK(rpc(2,"tools/call",{{"name","NotebookEdit"},{"arguments",edit}})["result"].object()["isError"].flag());
    CTEST_CHECK(!rpc(3,"tools/call",{{"name","Read"},{"arguments",ii::json::Object{{"path","book.ipynb"}}}})["result"].object()["isError"].flag());
    const auto result=rpc(4,"tools/call",{{"name","NotebookEdit"},{"arguments",edit}})["result"].object();
    CTEST_CHECK_MESSAGE(!result["isError"].flag(),ii::json::serialize(result).data());CTEST_COMPARE(result["structuredContent"].object()["cell_id"].text(),"first");
 }
};
int main(int argc, char** argv)
{
    
    if (argc > 2) { std::cerr << "Expected a case name or --offline" << std::endl; return 1; }
    const std::string_view selection = argc == 2 ? argv[1] : "";
    const bool offline = selection == "--offline";
    agent_ctest::CTestRunner runner(offline ? std::string_view{} : selection);
    NotebookTests tests;
    runner.run("replacementRequiresReadAndPreservesUnrelatedData", [&] { tests.replacementRequiresReadAndPreservesUnrelatedData(); });
    runner.run("actualCellIdPrecedesFallbackIndexAndInsertionIsAfter", [&] { tests.actualCellIdPrecedesFallbackIndexAndInsertionIsAfter(); });
    runner.run("conversionProducesValidFieldsAndOldFormatsUseIndexSelectors", [&] { tests.conversionProducesValidFieldsAndOldFormatsUseIndexSelectors(); });
    runner.run("largeAttributionHasImmutableBeforeAndAfterFiles", [&] { tests.largeAttributionHasImmutableBeforeAndAfterFiles(); });
    runner.run("invalidInputsAndDocumentsNeverWrite", [&] { tests.invalidInputsAndDocumentsNeverWrite(); });
    runner.run("rawCellsArraysAttachmentsAndFuturePayloadsArePreserved", [&] { tests.rawCellsArraysAttachmentsAndFuturePayloadsArePreserved(); });
    runner.run("readsAreBoundToContentOwnerAndRevisions", [&] { tests.readsAreBoundToContentOwnerAndRevisions(); });
    runner.run("permissionAliasesUseTheNotebookPathAndCanonicalTarget", [&] { tests.permissionAliasesUseTheNotebookPathAndCanonicalTarget(); });
    runner.run("boundsCancellationAndFailedArtifactsLeaveOriginalIntact", [&] { tests.boundsCancellationAndFailedArtifactsLeaveOriginalIntact(); });
    runner.run("directControlsKeepTranscriptAndExpireObservationsAfterCompaction", [&] { tests.directControlsKeepTranscriptAndExpireObservationsAfterCompaction(); });
    if (!offline)
        runner.run("modelBatchReadsBeforeEditingAndNativeControlsFollowWorktrees", [&] { tests.modelBatchReadsBeforeEditingAndNativeControlsFollowWorktrees(); });
    runner.run("apiAndMcpExposeOwnedNativeNotebookOperations", [&] { tests.apiAndMcpExposeOwnedNativeNotebookOperations(); });
    return runner.result();
}
