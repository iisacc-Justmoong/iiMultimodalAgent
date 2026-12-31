#include "../ConsumerWorkspace.h"
#include <PathInfo.h>
#include <FileOperations.h>
#include <iiMultimodalAgent/agent/Subagents.h>
#include <iostream>
namespace a=iiMultimodalAgent::agent;
class Model final:public a::Model {
    a::ModelReply generate(const a::ModelRequest& request,const iiLocalLLM::CancellationToken&,const iiLocalLLM::TextCallback&)override {
        return {request.messages.back().text,{}};
    }
};
int main(int argc,char** argv){
    
    try {
        agent_ctest::Workspace root;const auto workspace=root.join("workspace");iiFileProvider::fsio::ensureDirectory(workspace);
        auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions eo{.decision={.enabled=false}};eo.sessionsDirectory=root.join("parents");
        a::SubagentOptions so;so.workingDirectory=workspace;so.stateDirectory=root.join("children");
        so.profiles.enabled=true;so.profiles.projectBoundary=workspace;
        auto children=std::make_shared<a::Subagents>(model,registry,policy,eo,so);a::Subagents::attach(eo,children);
        a::Engine engine(model,registry,policy,eo);const auto parent=engine.createSession("local",workspace);
        auto first=engine.runSubagentTool(parent.id,"Agent",{{"prompt","INSTALLED_CHILD"}});
        if(first.isError||first.data["result"].object()["text"]!="INSTALLED_CHILD")return 1;
        const auto id=first.data["agentId"];
        auto resumed=engine.runSubagentTool(parent.id,"Agent",{{"resume",id},{"prompt","RESUMED_CHILD"},{"run_in_background",true}});
        if(resumed.isError||resumed.data["status"]!="async_launched")return 1;
        auto output=engine.runSubagentTool(parent.id,"AgentOutput",{{"agent_id",id},{"block",true},{"timeout_ms",5000}});
        if(output.isError||output.data["status"]!="completed"||output.data["result"].object()["text"]!="RESUMED_CHILD")return 1;
        if(engine.queuedInputs(parent.id)["count"]!=1||engine.subagentToolDefinitions().size()!=5)return 1;
        const auto profiles=engine.runSubagentTool(parent.id,"AgentProfiles");
        if(profiles.isError||profiles.data["profiles"].array().size()!=3||children->profiles().find("Explore").readOnly!=true)return 1;
        std::cout<<"installed subagent ABI, foreground, background, resume and notification passed\n";
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
