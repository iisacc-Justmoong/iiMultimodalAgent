#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <cstdint>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Engine.h>
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void require(bool ok,const char* message){if(!ok)throw std::runtime_error(message);}
void write(const std::string& path,const std::string& bytes){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openWrite(file,filePathForIO)&&agent_files::write(file,bytes)==bytes.size(),"Cannot write fixture");}
std::string read(const std::string& path){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);require(agent_files::openRead(file,filePathForIO),"Cannot read fixture");return agent_files::read(file,file.size());}
}
int main(int argc,char** argv){
    if(argc<3||argc>8)return 2;bool toolGrammar=true,qwenSampling=false,thinking=false,checkpoints=false,forks=false;
    for(int i=3;i<argc;++i){const auto option=std::string(argv[i]);
        if(option=="--no-tool-grammar")toolGrammar=false;else if(option=="--qwen-sampling")qwenSampling=true;
        else if(option=="--thinking"){thinking=true;qwenSampling=true;}else if(option=="--checkpoints")checkpoints=true;
        else if(option=="--forks"){forks=true;checkpoints=true;}else return 2;}
    try {
        agent_ctest::Workspace root;require(root.isValid(),"Cannot create fixture");
        const auto work=root.join("work");iiFileProvider::fsio::ensureDirectory(work);
        const auto marker="notebook_"+agent_ctest::uniqueSuffix().substr(0,12);
        const ii::json::Object preserved{{"cell_type","markdown"},{"id","keep"},{"source",ii::json::Array{"# Keep\n","한글 metadata"}},{"metadata",ii::json::Object{{"custom",true}}}};
        const ii::json::Object notebook{{"nbformat",4},{"nbformat_minor",5},{"metadata",ii::json::Object{{"language_info",ii::json::Object{{"name","python"}}},{"custom","preserved"}}},
            {"cells",ii::json::Array{ii::json::Object{{"cell_type","code"},{"id","main"},{"source","secret = \""+marker+"\""},{"metadata",ii::json::Object{}},
                {"execution_count",1},{"outputs",ii::json::Array{ii::json::Object{{"output_type","stream"},{"name","stdout"},{"text","old output"}}}}},preserved}}};
        const auto path=work+"/book.ipynb";const auto originalBytes=ii::json::serialize(notebook);write(path,originalBytes);
        const auto uri=std::string(argv[2]),catalog=iiFileProvider::fsio::PathInfo(std::string(argv[1])).join(modelId(uri));
        const auto manifest=parseModelManifest(ii::json::read_document(read(catalog+"/manifest.json")).value_or(ii::json::Item{}).object());
        const auto models=root.join("models"),package=models+'/'+manifest.id;iiFileProvider::fsio::ensureDirectory(package);
        for(const auto& item:manifest.files){const auto target=package+'/'+item.path;iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(target).parent());std::error_code error;
            std::filesystem::create_hard_link((catalog+'/'+item.path),target,error);require(!error||agent_ctest::copy(catalog+'/'+item.path,target),"Cannot provision model");}
        write(package+"/manifest.json",ii::json::serialize(manifestObject(manifest)));
        ServiceOptions so;so.modelsDirectory=models;so.maxCachedContexts=1;so.maxCachedContextTokens=4096;
        Service service(so);ModelLoadRequest load{uri,4096};load.options={{"tool_grammar",toolGrammar},{"enable_thinking",thinking}};(void)service.loadModel(load).get();
        auto model=std::make_shared<a::ServiceModel>(service);auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,work);
        auto rules=std::vector<a::PermissionRule>{{"NotebookEdit",a::PermissionBehavior::Allow}};
        if(checkpoints){rules.push_back({"Write",a::PermissionBehavior::Allow});rules.push_back({"RewindFiles",a::PermissionBehavior::Allow});}
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::DontAsk,rules);
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");options.projectContext.enabled=false;options.skills.enabled=false;options.compaction.automatic=false;options.toolSearch.enabled=false;
        options.fileCheckpointsEnabled=checkpoints;
        options.toolFilter=[](const a::ToolDefinition& tool){return std::set<std::string>{"Read","NotebookEdit"}.contains(tool.name);};
        ii::json::Array calls;options.hooks.push_back([&](const a::HookInput& input,const auto&){if(input.kind==a::HookKind::AfterTool)
            calls.push_back(ii::json::Object{{"name",input.call.name},{"arguments",input.call.arguments},{"result",input.result.data},{"is_error",input.result.isError}});return a::HookResult{};});
        a::Engine engine(model,registry,policy,options);const auto session=engine.createSession(uri,work,"Use real tools to observe the notebook and make the requested edit. Do not guess the secret. Never execute code.");
        a::RunRequest request{session.id,"Use Read to read book.ipynb completely. Find the source field of code cell main. Use NotebookEdit to replace that source, changing only the variable name secret to checked. Copy every other source character exactly, including the two quote characters around the value; do not add a third quote. Leave all other cells unchanged. Finally return only the string assigned to checked, without quote characters. The answer comes from the code cell source, not from outputs, text, or metadata fields."};
        request.maxTurns=6;request.generation.maxTokens=1024;request.generation.temperature=0;
        if(qwenSampling){request.generation.temperature=thinking?0.6:0.7;request.generation.topP=thinking?0.95:0.8;request.generation.topK=20;}
        const auto result=engine.run(request).result.get();std::cerr<<ii::json::serialize(a::toJson(result)).data()<<std::endl;
        std::cerr<<ii::json::serialize(ii::json::Object{{"tools",calls},{"notebook",ii::json::read_document(read(path)).value_or(ii::json::Item{}).object()}}).data()<<std::endl;
        const auto modelCalls=calls;
        const auto after=ii::json::read_document(read(path)).value_or(ii::json::Item{}).object();const auto cells=after["cells"].array();const auto first=cells[0].object();
        bool toolsSucceeded=true;std::string backup;
        for(const auto& call:modelCalls){const auto value=call.object();toolsSucceeded&=!value["is_error"].flag();
            if(value["name"]=="NotebookEdit")backup=value["result"].object()["backup_path"].text();}
        const bool backupPreserved=!backup.empty()&&ii::json::read_document(read(backup)).value_or(ii::json::Item{}).object()==notebook;
        const auto messageCount=engine.session(session.id).messages.size();const auto hostRead=engine.runNotebookTool(session.id,"Read",{{"notebook_path","book.ipynb"}});
        ii::json::Object checks{
            {"exact_answer",result.status==a::RunStatus::Completed&&ii::core::trim_ascii(result.text)==marker},
            {"tool_order",modelCalls.size()==2&&modelCalls[0].object()["name"]=="Read"&&modelCalls[1].object()["name"]=="NotebookEdit"},
            {"tools_succeeded",toolsSucceeded},
            {"exact_source",ii::core::trim_ascii(first["source"].text())=="checked = \""+marker+"\""},
            {"execution_cleared",first["outputs"].array().empty()&&first["execution_count"].null()},
            {"other_data_preserved",cells.size()==2&&cells[1].object()==preserved&&after["metadata"]==notebook["metadata"]},
            {"original_preserved_in_backup",backupPreserved},{"host_read",!hostRead.isError},
            {"host_transcript_unchanged",engine.session(session.id).messages.size()==messageCount}};
        ii::json::Object checkpointReport,forkReport;
        if(checkpoints){
            const auto changedBytes=read(path);const auto originalId=engine.session(session.id).messages.front().id;
            const auto saved=engine.checkpointFiles(session.id);const auto preview=engine.rewindFiles(session.id,originalId,true);
            checks["rewind_preview_unchanged"]=!preview.isError&&read(path)==changedBytes&&preview.data["filesChanged"].array().size()==1;
            const auto undo=engine.rewindFiles(session.id,originalId);checks["rewind_exact_original_bytes"]=!undo.isError&&read(path)==originalBytes;
            const auto redo=engine.rewindFiles(session.id,saved["message_id"].text());checks["rewind_exact_edited_bytes"]=!redo.isError&&read(path)==changedBytes;
            checks["rewind_transcript_unchanged"]=engine.session(session.id).messages.size()==messageCount;
            checkpointReport={{"preview",preview.data},{"undo",undo.data},{"redo",redo.data},{"history",engine.fileCheckpoints(session.id)}};
            if(forks){
                const auto child=engine.forkSession(session.id);std::string childBackup;
                for(const auto& message:child.messages)if(message.data.contains("backup_path"))childBackup=message.data["backup_path"].text();
                checks["fork_copied_backup"]=!childBackup.empty()&&childBackup!=backup&&read(childBackup)==originalBytes;
                require(agent_files::removeOwned(iiFileProvider::fsio::PathInfo(root.join("sessions/"+session.id+"/artifacts")).spelling()),"Cannot remove parent artifacts in fixture");
                require(agent_files::removeOwned(iiFileProvider::fsio::PathInfo(root.join("sessions/file-checkpoints/"+session.id)).spelling()),"Cannot remove parent checkpoint fixture");
                const auto beforeCalls=calls.size();auto follow=request;follow.sessionId=child.id;
                follow.prompt="Use Read to read the complete backup notebook at "+childBackup+". Return only the string assigned to secret in code cell main, without quote characters. Read that exact backup path now. Do not change any files.";
                const auto answer=engine.run(follow).result.get();ii::json::Array childCalls;for(std::ptrdiff_t i=beforeCalls;i<calls.size();++i)childCalls.push_back(calls[i]);
                checks["fork_native_answer"]=answer.status==a::RunStatus::Completed&&answer.text==marker;
                checks["fork_native_reads_owned_backup"]=childCalls.size()==1&&childCalls[0].object()["name"]=="Read"
                    &&childCalls[0].object()["arguments"].object()["path"]==childBackup&&!childCalls[0].object()["is_error"].flag();
                checks["fork_native_does_not_edit"]=read(path)==changedBytes;
                const auto restored=engine.rewindFiles(child.id,originalId);checks["fork_rewind_after_parent_removed"]=!restored.isError&&read(path)==originalBytes;
                const auto replay=engine.rewindFiles(child.id,saved["message_id"].text());checks["fork_redo_exact_bytes"]=!replay.isError&&read(path)==changedBytes;
                forkReport={{"child_session_id",child.id},{"answer",a::toJson(answer)},{"tools",childCalls},{"backup",childBackup},{"undo",restored.data},{"redo",replay.data}};
            }
        }
        bool passed=true;for(const auto& value:checks)passed&=value.second.flag();
        const ii::json::Object report{{"passed",passed},{"checks",checks},{"file_checkpoints",checkpointReport},{"session_fork",forkReport},{"model",uri},{"model_requests_unmodified",true},{"marker",marker},{"answer",a::toJson(result)},
            {"tools",modelCalls},{"notebook",after},{"context_tokens",4096},{"cached_contexts",1},{"tool_grammar",toolGrammar},{"original_preserved_in_backup",backupPreserved},
            {"thinking",thinking},{"sampling",thinking?"qwen-thinking":qwenSampling?"qwen-nonthinking":"greedy"},{"temperature",request.generation.temperature},{"top_p",request.generation.topP},
            {"top_k",request.generation.topK},{"min_p",request.generation.minP},{"seed",std::int64_t(request.generation.seed)},
            {"host_transcript_unchanged",checks["host_transcript_unchanged"]}};
        std::cout<<ii::json::serialize(report).data()<<std::endl;
        require(passed,"Native notebook scenario failed; see the individual checks in the JSON report");
    }catch(const std::exception& error){std::cerr<<error.what()<<std::endl;return 1;}return 0;
}
