#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <set>
#include <AgentFiles.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Teams.h>
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void put(const std::string& path,const std::string& bytes){iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent());iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(f,fPathForIO)||agent_files::write(f,bytes)!=bytes.size())throw std::runtime_error("Cannot write fixture");}
void print(const ii::json::Object& value){std::cout<<ii::json::serialize(value).data()<<std::endl;}
bool used(const a::Session& session,const std::string& tool,const std::string& marker){
    std::set<std::string> ids;for(const auto& m:session.messages){for(const auto& c:m.toolCalls)if(c.name==tool)ids.insert(c.id);
        if(m.role==a::MessageRole::Tool&&!m.isError&&ids.contains(m.toolCallId)&&m.text.contains(marker))return true;}return false;
}
}
int main(int argc,char** argv){
    if(argc!=3)return 2;
    try{
        agent_ctest::Workspace root;if(!root.isValid())return 1;
        const auto source=iiFileProvider::fsio::PathInfo(std::string(argv[1])).join(modelId(std::string(argv[2])));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(source+"/manifest.json");if(!agent_files::openRead(file,filePathForIO)||file.size()>1024*1024)throw std::runtime_error("Invalid manifest");
        auto manifest=parseModelManifest(ii::json::read_document(agent_files::read(file,file.size())).value_or(ii::json::Item{}).object());if(modelUri(manifest.id)!=std::string(argv[2]))throw std::runtime_error("Wrong model identity");
        manifest.id="team-fixture";const auto models=root.join("models"),package=models+"/"+manifest.id;
        for(const auto& f:manifest.files){const auto path=package+"/"+f.path;iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent());std::filesystem::create_hard_link((source+"/"+f.path),path);}
        put(package+"/manifest.json",ii::json::serialize(manifestObject(manifest)));const auto workspace=root.join("work");iiFileProvider::fsio::ensureDirectory(workspace);
        ServiceOptions so;so.modelsDirectory=models;so.maxCachedContexts=1;so.maxCachedContextTokens=8192;Service service(so);const auto uri=modelUri(manifest.id);
        ModelLoadRequest load{uri,8192};load.options={{"enable_thinking",false},{"tool_grammar",true}};(void)service.loadModel(load).get();
        auto model=std::make_shared<a::ServiceModel>(service);auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,workspace);
        for(const auto& definition:registry->definitions())if(definition.name!="Read")registry->remove(definition.name);
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("sessions");
        eo.projectContext.enabled=false;eo.skills.enabled=false;eo.toolSearch.enabled=false;eo.taskToolsEnabled=true;eo.taskToolsDeferred=false;eo.compaction.automatic=false;
        eo.maxToolCallsPerTurn=1;
        a::TeamsOptions config;config.workingDirectory=workspace;config.maxTurns=8;config.maxRuntimeMs=180000;config.generation.temperature=0;config.generation.maxTokens=1024;
        config.autoClaimTasks=false; // This fixture qualifies explicit messages; team_task_runtime_smoke covers automatic work.
        a::SubagentDefinition profile;profile.tools={"Read","TaskCreate","TaskList","SendMessage"};
        profile.systemPrompt="Every new assignment requires fresh observations. Call exactly ONE tool per response and WAIT for its result. Read the file first, then create the requested task, then send the observed file marker to team-lead. SendMessage requires separate top-level to, summary, and message arguments. Use a short summary string and put the exact fresh file marker in the message string. Finish every requested step before saying done.";
        config.definitions={profile};
        auto teams=std::make_shared<a::Teams>(model,registry,policy,eo,config);a::Teams::attach(eo,teams);a::Engine engine(model,registry,policy,eo);
        const auto leader=engine.createSession(uri,workspace);a::ToolContext owner{leader.id,{},workspace};teams->create(owner,{{"team_name","native"}});
        std::string member;bool all=true;print({{"qualification","teams"},{"model",std::string(argv[2])},{"context_tokens",8192},{"max_cached_contexts",1},{"max_tokens",config.generation.maxTokens},{"max_tool_calls_per_turn",eo.maxToolCallsPerTurn},{"load_options",load.options}});
        for(int phase=0;phase<2;++phase){
            const auto marker="TEAM_"+agent_ctest::uniqueSuffix().substr(0,16);put(workspace+"/shared-note.txt",marker);
            const std::string prompt="Use Read to read shared-note.txt now. Its entire contents are a marker. Call TaskCreate with subject exactly that observed marker and description 'Observed local team evidence'. Then call SendMessage with to 'team-lead', summary 'Local file observed', and message exactly the observed marker. Finally say done. Do not guess the marker.";
            if(!phase)member=teams->spawn(owner,{{"name","reader"},{"prompt",prompt}}).data["session_id"].text();
            else teams->send(owner,{{"to","reader"},{"summary","Repeat against changed local bytes"},{"message","The file has changed since your previous assignment. Ignore every earlier marker and create a new task using only the value returned by a fresh Read in this assignment. "+prompt}});
            const auto state=teams->wait(leader.id,180000);const auto transcript=a::SessionStore(eo.sessionsDirectory+"/teams/sessions").load(member);
            bool shared=false,notified=false;for(const auto& v:engine.runTaskTool(leader.id,"TaskList").data["tasks"].array())shared|=v.object()["subject"]==marker;
            for(const auto& v:teams->inbox(leader.id)["messages"].array())notified|=v.object()["from"]=="reader"&&v.object()["message"]==marker;
            const bool read=used(transcript,"Read",marker),created=used(transcript,"TaskCreate",marker),sent=used(transcript,"SendMessage",marker),paired=a::pendingToolCalls(transcript.messages).empty();
            bool completed=false;for(const auto& value:state["team"].object()["members"].array()){const auto m=value.object();if(m["name"]=="reader")completed=m["status"]=="idle"&&m["result"].object()["status"]=="completed";}
            const bool passed=state["idle"].flag()&&completed&&read&&created&&sent&&paired&&shared&&notified;all&=passed;
            print({{"phase",phase?"followup":"initial"},{"passed",passed},{"completed",completed},{"read",read},{"task_created",created},{"message_sent",sent},{"shared_task_visible",shared},{"leader_received",notified},{"paired",paired},{"state",state}});
            if(!passed){ii::json::Array messages;for(const auto& message:transcript.messages)messages.push_back(a::toJson(message));print({{"failed_phase_transcript",phase?"followup":"initial"},{"messages",messages}});break;}
        }
        const auto stopped=teams->stop(leader.id,"reader");const auto removed=teams->remove(owner);
        all&=stopped["stopped"].flag()&&!removed.isError&&teams->status(leader.id)["team"].null();
        print({{"passed",all},{"stopped",stopped},{"removed",removed.data},{"leader_pending_inputs",engine.queuedInputs(leader.id)["count"]}});return all?0:1;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
