#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <AgentFiles.h>
#include <RequestId.h>
#include "iiMultimodalAgent/agent/Subagents.h"
#include <filesystem>
#include <iostream>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
void put(const std::string& path,const std::string& bytes){iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(path).parent());iiFileProvider::native::Device f(false); const auto fPathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openWrite(f,fPathForIO)||agent_files::write(f,bytes)!=bytes.size())throw std::runtime_error("write failed");}
std::string secret(){return "CHILD_"+agent_ctest::uniqueSuffix().substr(0,16);}
void print(const ii::json::Object& data){std::cout<<ii::json::serialize(data).data()<<std::endl;}
bool observed(const a::Session& session,const std::string& value){
    std::set<std::string> reads;
    for(const auto& m:session.messages) {
        if(m.role==a::MessageRole::Assistant)for(const auto& c:m.toolCalls)if(c.name=="Read")reads.insert(c.id);
        if(m.role==a::MessageRole::Tool&&!m.isError&&reads.contains(m.toolCallId)&&m.text.contains(value))return true;
    }
    return false;
}
}
int main(int argc,char** argv){
    if(argc!=3)return 2;
    try {
        agent_ctest::Workspace root;if(!root.isValid())return 1;
        const auto source=iiFileProvider::fsio::PathInfo(std::string(argv[1])).join(modelId(std::string(argv[2])));
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(iiFileProvider::fsio::PathInfo(source).join("manifest.json"));if(!agent_files::openRead(file,filePathForIO)||file.size()>1024*1024)throw std::runtime_error("Invalid model manifest");
        auto manifest=parseModelManifest(ii::json::read_document(agent_files::read(file,file.size())).value_or(ii::json::Item{}).object());
        if(modelUri(manifest.id)!=std::string(argv[2]))throw std::runtime_error("Wrong catalog identity");
        manifest.id="subagent-fixture";const auto models=root.join("models"),package=models+"/"+manifest.id;
        for(const auto& f:manifest.files){const auto to=iiFileProvider::fsio::PathInfo(package).join(f.path);iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(to).parent());std::filesystem::create_hard_link(iiFileProvider::fsio::PathInfo(source).join(f.path),to);}
        put(package+"/manifest.json",ii::json::serialize(manifestObject(manifest)));
        const auto workspace=root.join("workspace");iiFileProvider::fsio::ensureDirectory(workspace);
        ServiceOptions serviceOptions;serviceOptions.modelsDirectory=models;serviceOptions.maxCachedContexts=1;
        Service service(serviceOptions);const auto uri=modelUri(manifest.id);
        ModelLoadRequest load{uri,8192};load.options={{"enable_thinking",false},{"tool_grammar",false}};
        print({{"qualification","subagents"},{"manifest",manifestObject(manifest)},{"context_tokens",8192},{"max_cached_contexts",1},{"load_options",load.options}});
        (void)service.loadModel(load).get();
        auto model=std::make_shared<a::ServiceModel>(service);auto registry=std::make_shared<a::ToolRegistry>();a::registerWorkspaceTools(*registry,workspace);
        for(const auto& t:registry->definitions())if(t.name!="Read")registry->remove(t.name);
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Default,std::vector<a::PermissionRule>{{"Agent",a::PermissionBehavior::Allow}});
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("parents");eo.maxConcurrentRuns=1;eo.projectContext.enabled=false;eo.compaction.automatic=false;
        a::SubagentOptions so;so.workingDirectory=workspace;so.stateDirectory=root.join("children");so.maxTurns=6;so.maxRuntimeMs=180000;so.generation.temperature=0;so.generation.maxTokens=2048;
        so.profiles.enabled=true;so.profiles.includeBuiltins=false;so.profiles.projectBoundary=workspace;
        put(workspace+"/.claude/agents/reader.md","---\nname: general-purpose\ndescription: Read a local file and report its exact observed contents.\ntools: Read\nskills: [read-evidence]\n---\nUse Read to inspect the requested file, then report its exact contents. Do not guess.\n");
        put(workspace+"/.claude/skills/read-evidence/SKILL.md","---\ndescription: Observe file contents\n---\nRead the requested file with the available tool before reporting its contents.\n");
        int lifecycleStarts=0,lifecycleStops=0;
        eo.hooks.push_back([&](const a::HookInput& input,const CancellationToken&){if(input.kind==a::HookKind::SubagentStart)++lifecycleStarts;if(input.kind==a::HookKind::SubagentStop)++lifecycleStops;return a::HookResult{};});
        auto agents=std::make_shared<a::Subagents>(model,registry,policy,eo,so);a::Subagents::attach(eo,agents);
        a::Engine engine(model,registry,policy,eo);bool all=true;
        for(const bool fork:{false,true}) {
            const auto expected=secret();put(workspace+"/secret.txt",expected);const auto parent=engine.createSession(uri,workspace);
            if(fork){auto lease=a::SessionStore(eo.sessionsDirectory).acquire(parent.id);lease->append({{},a::MessageRole::User,"The target file is secret.txt. A delegated child should read that file."});}
            a::RunRequest request{parent.id};request.generation=so.generation;request.maxTurns=6;
            request.prompt=fork?"Call Agent with fork_context true and prompt: Read the target file identified in the inherited context and return its exact contents. Return the child's observed result as your final answer."
                :"Call Agent to delegate this task to a separate child: Use Read to read secret.txt and return its exact contents. Then return the child's observed result as your final answer.";
            bool delegated=false;
            const auto result=engine.run(request,[&](const a::Event& e){if(e.kind==a::EventKind::ToolStarted&&e.data["name"]=="Agent")delegated=true;if(e.kind!=a::EventKind::ModelDelta&&e.kind!=a::EventKind::ToolProgress)print(a::toJson(e));}).result.get();
            const auto list=agents->list(parent.id);bool read=false,childCompleted=false,context=false;
            for(const auto& item:list){const auto state=agents->output(parent.id,item.object()["agentId"].text(),true,180000);
                const auto transcript=a::SessionStore(so.stateDirectory+"/sessions").load(state["session_id"].text());
                read|=observed(transcript,expected);childCompleted|=state["status"]=="completed"&&state["result"].object()["text"].text().contains(expected);
                if(fork)for(const auto& m:transcript.messages)context|=m.text=="The target file is secret.txt. A delegated child should read that file.";
                bool preload=false;for(const auto& m:transcript.messages)preload|=m.metadata.contains("iilocal.skill");
                all&=preload&&state["profile"].object()["source"]=="project"&&!state["profile"].object()["sha256"].text().empty();
                print({{"child",state},{"profile_skill_preloaded",preload}});
            }
            const bool pass=result.status==a::RunStatus::Completed&&delegated&&read&&childCompleted&&result.text.contains(expected)&&(!fork||context)&&a::pendingToolCalls(engine.session(parent.id).messages).empty();
            all&=pass;print({{"phase",fork?"fork":"foreground"},{"passed",pass},{"expected_contents",expected},{"delegated",delegated},{"observed",read},{"child_completed",childCompleted},{"fork_context_present",context},{"result",a::toJson(result)}});
        }
        const auto parent=engine.createSession(uri,workspace);a::ToolContext context{parent.id,{},workspace};context.sessionSnapshot=std::make_shared<a::Session>(parent);
        std::string id;
        for(const bool resume:{false,true}) {
            const auto expected=secret();put(workspace+"/background.txt",expected);
            ii::json::Object args{{"prompt","Use Read to read background.txt again now and return its exact current contents."},{"run_in_background",true}};if(resume)args["resume"]=id;
            const auto accepted=agents->run(context,args);id=accepted.data["agentId"].text();const auto result=agents->output(parent.id,id,true,180000);
            const auto transcript=a::SessionStore(so.stateDirectory+"/sessions").load(result["session_id"].text());
            const bool read=observed(transcript,expected);const auto queue=engine.queuedInputs(parent.id);
            const bool pass=accepted.data["status"]=="async_launched"&&result["status"]=="completed"&&read&&result["result"].object()["text"].text().contains(expected)
                &&queue["count"].int32()==(resume?2:1)&&a::pendingToolCalls(transcript.messages).empty();
            all&=pass;print({{"phase",resume?"resume":"background"},{"passed",pass},{"observed",read},{"notification_count",queue["count"]},{"result",result}});
        }
        all&=lifecycleStarts>=4&&lifecycleStops>=4;
        print({{"phase","profile_lifecycle"},{"passed",all},{"subagent_start_count",lifecycleStarts},{"subagent_stop_count",lifecycleStops}});
        return all?0:1;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
