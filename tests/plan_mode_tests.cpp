#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <memory>
#include <AgentFiles.h>
#include "native_link.h"
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/Api.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include <iiMultimodalAgent/agent/PermissionRequests.h>
#include <iiMultimodalAgent/agent/PermissionSettings.h>
#include <iiMultimodalAgent/agent/CommandHooks.h>
#include <iiMultimodalAgent/agent/Subagents.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <thread>
#include <future>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
using namespace std::chrono_literals;
namespace {
bool tryWrite(const std::string& path,const std::string& bytes) {
    iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);return agent_files::openWrite(file,filePathForIO)&&agent_files::write(file,bytes)==bytes.size();
}
void write(const std::string& path,const std::string& bytes) {
    if(!tryWrite(path,bytes))throw std::runtime_error("Fixture write failed");
}
std::string read(const std::string& path){iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(path);if(!agent_files::openRead(file,filePathForIO))throw std::runtime_error("Fixture read failed");return agent_files::read(file,file.size());}
class Model final:public a::Model {
public:
    int turn=0;std::vector<a::ModelRequest> requests;
    std::function<a::ModelReply(const a::ModelRequest&)> generateReply;
    a::ModelReply generate(const a::ModelRequest& r,const CancellationToken&,const TextCallback&) override {
        requests.push_back(r);++turn;if(generateReply)return generateReply(r);
        if(turn==1)return {{},{{"enter","EnterPlanMode",{}}}};
        return {"DONE",{}};
    }
};
struct Fixture {
    agent_ctest::Workspace root;std::string workspace=root.join("work");
    std::shared_ptr<a::ToolRegistry> registry=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<const a::PermissionPolicy> policy=std::make_shared<a::RulePolicy>();
    std::shared_ptr<a::PlanMode> plans; a::ToolRunnerOptions options;
    Fixture(bool withinWorkspace=false) {
        iiFileProvider::fsio::ensureDirectory(workspace);plans=std::make_shared<a::PlanMode>(withinWorkspace?workspace+"/.private-plans":root.join("plans"));
        a::registerWorkspaceTools(*registry,workspace);for(auto tool:plans->tools(policy,false))registry->add(std::move(tool));
        options.planning=plans;options.permission=[](const auto& call,const auto&,const auto&){return call.name=="ExitPlanMode";};
    }
    a::ToolContext context(std::string id="owner"){return {id,"run",workspace,root.join("artifacts")};}
    a::ToolResult run(std::string name,ii::json::Object args={},std::string id="owner",a::EventCallback event={}) {
        return a::ToolRunner(registry,policy,options).run({"call",name,args},context(id),event);
    }
    std::string plan(std::string id="owner"){return plans->status(id)["plan_file_path"].text();}
    void draft(std::string content="Read the source, change the parser, and run tests.") {
        const auto entered=run("EnterPlanMode");if(entered.isError)throw std::runtime_error(entered.text);
        const auto value=run("Write",{{"path",plan()},{"content",std::string(content)}});
        if(value.isError)throw std::runtime_error(value.text);
    }
};
}
class PlanModeTests final {
public:
    void activePlanPublishesItsExactWritePathWithoutRestrictingProjectReads() {
        agent_ctest::Workspace root;auto registry=std::make_shared<a::ToolRegistry>();auto model=std::make_shared<Model>();
        a::registerWorkspaceTools(*registry,root.path());const auto original=registry->get("Write").definition.inputSchema;
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("state");options.planToolsEnabled=true;
        options.skills.enabled=false;options.projectContext.enabled=false;options.compaction.automatic=false;
        model->generateReply=[](const auto&)->a::ModelReply{return {"DONE"};};
        a::Engine engine(model,registry,std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),options);
        const auto id=engine.createSession("fixture",root.path()).id;CTEST_CHECK(!engine.runPlanTool(id,"EnterPlanMode").isError);
        const auto path=engine.planStatus(id)["plan_file_path"].text();
        CTEST_COMPARE(engine.run({id,"Inspect the project and draft the plan"}).result.get().status,a::RunStatus::Completed);
        int checked=0;
        for(const auto& tool:model->requests.back().tools) {
            const auto property=tool.inputSchema["properties"].object()["path"].object();
            if(tool.name=="Write"||tool.name=="Edit"){CTEST_COMPARE(property["enum"].array(),ii::json::Array{path});++checked;}
            if(tool.name=="Read")CTEST_CHECK(!property.contains("enum"));
        }
        CTEST_COMPARE(checked,2);CTEST_COMPARE(registry->get("Write").definition.inputSchema,original);
    }
    void verificationAgentCannotReadAnotherSessionsPlanInsideWorkspace() {
        agent_ctest::Workspace root;auto registry=std::make_shared<a::ToolRegistry>();auto model=std::make_shared<Model>();
        a::registerWorkspaceTools(*registry,root.path());
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("state");options.planToolsEnabled=true;
        options.skills.enabled=false;options.projectContext.enabled=false;options.compaction.automatic=false;
        a::CommandHookOptions limits;limits.workingDirectory=root.path();
        options.hooks={a::CommandHooks({{"hooks",ii::json::Object{{"Stop",ii::json::Array{ii::json::Object{{"hooks",ii::json::Array{
            ii::json::Object{{"type","agent"},{"prompt","Verify the result."}}}}}}}}}},limits).callback()};
        std::string foreign,owned;int checks=0;bool denied=false,leaked=false,ownedRead=false,hiddenSearch=false;
        model->generateReply=[&](const a::ModelRequest& request)->a::ModelReply {
            if(!request.verificationAgent)return {"DONE"};
            if(++checks==1)return {{},{{"read","Read",{{"path",foreign}}},{"owned","Read",{{"path",owned}}},
                {"state","Read",{{"path",iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(owned).parent()).join("state.json")}}},
                {"glob","Glob",{{"pattern","**/plan.md"}}},{"grep","Grep",{{"path",iiFileProvider::fsio::PathInfo(foreign).parent()},{"pattern","FOREIGN_PLAN_SECRET"}}}}};
            const auto n=request.messages.size();denied=request.messages[n-5].isError&&request.messages[n-3].isError;
            leaked=request.messages[n-5].text.contains("FOREIGN_PLAN_SECRET");
            ownedRead=!request.messages[n-4].isError&&request.messages[n-4].text.contains("OWNER_PLAN");
            hiddenSearch=!request.messages[n-2].isError&&!request.messages[n-2].text.contains("plan.md")
                &&request.messages[n-1].isError;
            return {{},{{"result","StructuredOutput",{{"ok",true}}}}};
        };
        a::Engine engine(model,registry,policy,options);const auto owner=engine.createSession("fixture",root.path()).id;
        const auto other=engine.createSession("fixture",root.path()).id;
        CTEST_CHECK(!engine.runPlanTool(owner,"EnterPlanMode").isError);CTEST_CHECK(!engine.runPlanTool(other,"EnterPlanMode").isError);
        foreign=engine.planStatus(other)["plan_file_path"].text();write(foreign,"FOREIGN_PLAN_SECRET");
        owned=engine.planStatus(owner)["plan_file_path"].text();write(owned,"OWNER_PLAN");
        CTEST_COMPARE(engine.run({owner,"Finish the task"}).result.get().status,a::RunStatus::Completed);
        CTEST_COMPARE(checks,2);CTEST_CHECK_MESSAGE(denied&&!leaked,"Verifier read another session's private plan");CTEST_CHECK(ownedRead);CTEST_CHECK(hiddenSearch);
    }
    void subagentKeepsPlanningRestrictionsAndCannotReadForeignPlan(bool configuredPlanning) {
        agent_ctest::Workspace root;auto registry=std::make_shared<a::ToolRegistry>();auto model=std::make_shared<Model>();
        const auto work=root.join("work");CTEST_CHECK(iiFileProvider::fsio::ensureDirectory(work));
        a::registerWorkspaceTools(*registry,work);auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=work+"/state";options.planToolsEnabled=true;
        options.permission=[](const auto&,const auto&,const auto&){return true;};
        options.skills.enabled=false;options.projectContext.enabled=false;options.compaction.automatic=false;
        a::Engine engine(model,registry,policy,options);const auto parent=engine.createSession("fixture",work);
        const auto other=engine.createSession("fixture",work).id;
        CTEST_CHECK(!engine.runPlanTool(parent.id,"EnterPlanMode").isError);CTEST_CHECK(!engine.runPlanTool(other,"EnterPlanMode").isError);
        const auto foreign=engine.planStatus(other)["plan_file_path"].text();write(foreign,"FOREIGN_PLAN_SECRET");
        bool readDenied=false,writeDenied=false,hidden=true,hiddenSearch=false;int attempts=0;
        model->generateReply=[&](const a::ModelRequest& request)->a::ModelReply {
            for(const auto& t:request.tools)hidden&=t.name!="EnterPlanMode"&&t.name!="ExitPlanMode";
            if(request.messages.back().role!=a::MessageRole::Tool) {
                const auto prefix=std::to_string(++attempts)+"-";
                return {{},{{prefix+"read","Read",{{"path",foreign}}},
                    {prefix+"write","Write",{{"path","forbidden.txt"},{"content","NO"}}},{prefix+"glob","Glob",{{"pattern","**/plan.md"}}},
                    {prefix+"grep","Grep",{{"path",iiFileProvider::fsio::PathInfo(foreign).parent()},{"pattern","FOREIGN_PLAN_SECRET"}}}}};
            }
            const auto n=request.messages.size();readDenied=request.messages[n-4].isError;writeDenied=request.messages[n-3].isError;
            hiddenSearch=!request.messages[n-2].isError&&!request.messages[n-2].text.contains("plan.md")
                &&request.messages[n-1].isError;
            return {"DONE"};
        };
        a::SubagentOptions child;child.workingDirectory=work;child.stateDirectory=root.join("children");
        auto childHost=options;childHost.planToolsEnabled=configuredPlanning;
        a::Subagents agents(model,registry,policy,childHost,child);a::ToolContext context{parent.id,{},work};
        context.sessionSnapshot=std::make_shared<a::Session>(parent);context=engine.planning()->scope(std::move(context),*policy);
        const auto result=agents.run(context,{{"prompt","Inspect and try a write"}});
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(hidden&&writeDenied);CTEST_CHECK(!agent_ctest::exists(work+"/forbidden.txt"));
        CTEST_CHECK_MESSAGE(readDenied,"Subagent read another session's private plan");CTEST_CHECK(hiddenSearch);
        CTEST_CHECK(!engine.runPlanTool(parent.id,"ExitPlanMode").isError);
        context={parent.id,{},work};context.sessionSnapshot=std::make_shared<a::Session>(parent);
        context=engine.planning()->scope(std::move(context),*policy);CTEST_CHECK(!context.planModeActive);
        readDenied=false;writeDenied=false;hiddenSearch=false;
        const auto resumed=agents.run(context,{{"prompt","Inspect again"},{"resume",result.data["agentId"]}});
        CTEST_CHECK_MESSAGE(!resumed.isError,ii::json::serialize(resumed.data).data());CTEST_CHECK(readDenied&&writeDenied&&hiddenSearch);
    }
    void mcpEngineWrapperCanEnterPlanningAndKeepTaskControlsUsable() {
        agent_ctest::Workspace root;auto registry=std::make_shared<a::ToolRegistry>();auto model=std::make_shared<Model>();
        auto policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");options.planToolsEnabled=true;options.planToolsDeferred=false;
        options.taskToolsEnabled=true;options.projectContext.enabled=false;options.compaction.automatic=false;
        auto engine=std::make_shared<a::Engine>(model,registry,policy,options);
        a::McpServerOptions config;config.engine=engine;config.model="fixture";config.workingDirectory=root.path();
        auto server=a::mcpServerOptions(registry,policy,config);mcp::ServerRequestContext request;request.sessionId="wire";
        auto call=[&](const std::string& name,const ii::json::Object& args=ii::json::Object{}){return server.handlers.at("tools/call")({{"name",name},{"arguments",args}},request);};
        const auto run=call("iiLocalLLM.agent.run",{{"prompt","Plan the change"}});CTEST_CHECK_MESSAGE(!run["isError"].flag(),(std::string(ii::json::serialize(run))).c_str());
        const auto status=server.controlHandlers.at("iisacc/plan/status")({},request);CTEST_COMPARE(status["phase"],"planning");
        CTEST_CHECK(!call("TaskCreate",{{"subject","Plan task"},{"description","Check a scoped task"}})["isError"].flag());
        const auto continued=call("iiLocalLLM.agent.run",{{"prompt","Continue planning"}});CTEST_CHECK_MESSAGE(!continued["isError"].flag(),(std::string(ii::json::serialize(continued))).c_str());
        CTEST_CHECK(!call("iiLocalLLM.agent.clear")["isError"].flag());CTEST_COMPARE(server.controlHandlers.at("iisacc/plan/status")({},request)["phase"],"inactive");
        server.onClosed("wire");
    }
    void transitionInvalidatesAnAlreadyPreparedProjectWrite() {
        Fixture f;f.policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
        const auto result=f.run("Write",{{"path","project.txt"},{"content","should not commit"}},"owner",[&](const a::Event& event) {
            if(event.kind==a::EventKind::ToolStarted) {
                const auto entered=f.run("EnterPlanMode");if(entered.isError)throw std::runtime_error(entered.text);
            }
        });
        CTEST_CHECK(result.isError);CTEST_CHECK(result.text.contains("Planning state changed"));CTEST_CHECK(!agent_ctest::exists(f.workspace+"/project.txt"));
    }
    void permissiveCustomPolicyCannotBypassPlanning() {
        class Allow final:public a::PermissionPolicy {public:a::PermissionDecision decide(const a::ToolDefinition&,const ii::json::Object&,const a::ToolContext&)const override{return {a::PermissionBehavior::Allow,{}};}};
        Fixture f;f.policy=std::make_shared<Allow>();f.draft();CTEST_CHECK(f.run("Write",{{"path","bad.txt"},{"content","blocked"}}).isError);
        int reviews=0;f.options.permission=[&](const auto&,const auto&,const auto&){++reviews;return true;};
        CTEST_CHECK(!f.run("ExitPlanMode").isError);CTEST_COMPARE(reviews,1);
    }
    void deferredPlanningToolsCanBeDiscovered() {
        agent_ctest::Workspace root;auto model=std::make_shared<Model>();model->generateReply=[raw=model.get()](const a::ModelRequest&) -> a::ModelReply {
            if(raw->turn==1)return {{},{{"search","ToolSearch",{{"query","select:EnterPlanMode"}}}}};
            if(raw->turn==2)return {{},{{"enter","EnterPlanMode",{}}}};return {"DONE",{}};
        };
        a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");options.planToolsEnabled=true;options.compaction.automatic=false;options.projectContext.enabled=false;
        a::Engine engine(model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(),options);
        const auto id=engine.createSession("fixture",root.path()).id;const auto result=engine.run({id,"Plan"}).result.get();
        CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_COMPARE(engine.planStatus(id)["phase"],"planning");
        CTEST_CHECK(std::any_of(model->requests[1].tools.begin(),model->requests[1].tools.end(),[](const auto& t){return t.name=="EnterPlanMode";}));
        model->generateReply={};
    }
    void modelCanEnterPlanningAndReceivesCurrentState() {
        agent_ctest::Workspace root;a::EngineOptions options{.decision={.enabled=false}};options.sessionsDirectory=root.join("sessions");
        options.compaction.automatic=false;options.projectContext.enabled=false;options.planToolsEnabled=true;options.planToolsDeferred=false;
        auto model=std::make_shared<Model>();a::Engine engine(model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(),options);
        const auto id=engine.createSession("fixture",root.path()).id;
        CTEST_COMPARE(engine.run({id,"Prepare an implementation plan"}).result.get().status,a::RunStatus::Completed);
        const auto session=engine.session(id);
        const auto result=std::find_if(session.messages.begin(),session.messages.end(),[](const auto& m){return m.toolCallId=="enter";});
        CTEST_CHECK(result!=session.messages.end());CTEST_CHECK_MESSAGE(!result->isError,(result->text).c_str());
        CTEST_COMPARE(engine.planStatus(id)["phase"],"planning");CTEST_COMPARE(engine.permissions(id)["mode"],"plan");
        CTEST_CHECK(std::any_of(model->requests.back().messages.begin(),model->requests.back().messages.end(),[](const auto& m){return m.metadata["iilocal.plan_state"].flag();}));
    }
    void ownedPlanIsTheOnlyWritableFileAndApprovalRestoresPolicy() {
        Fixture f;f.policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);f.draft();
        CTEST_CHECK(f.run("Write",{{"path","project.txt"},{"content","bad"}}).isError);
        CTEST_CHECK(f.run("Bash",{{"command","printf forbidden > project.txt"}}).isError);CTEST_CHECK(!agent_ctest::exists(f.workspace+"/project.txt"));
        CTEST_CHECK(!f.run("Read",{{"path",f.plan()}}).isError);
        CTEST_CHECK(!f.run("Edit",{{"path",f.plan()},{"old_string","parser"},{"new_string","tokenizer"}}).isError);
        int reviews=0;f.options.permission=[&](const auto&,const auto&,const auto&){++reviews;return true;};
        const auto exit=f.run("ExitPlanMode");CTEST_CHECK_MESSAGE(!exit.isError,(exit.text).c_str());CTEST_COMPARE(reviews,1);
        CTEST_COMPARE(f.plans->status("owner")["phase"],"approved");CTEST_CHECK(f.plans->status("owner")["approval_current"].flag());
        CTEST_CHECK(!f.run("Write",{{"path","project.txt"},{"content","implemented"}}).isError);
        CTEST_CHECK(f.run("Write",{{"path",f.plan()},{"content","unreviewed"}}).isError);
    }
    void deniedOrForgedExitLeavesPlanningActive() {
        Fixture f;f.draft();f.options.permission=[](const auto&,const auto&,const auto&){return false;};
        CTEST_CHECK(f.run("ExitPlanMode").isError);CTEST_COMPARE(f.plans->status("owner")["phase"],"planning");
        CTEST_CHECK(f.run("ExitPlanMode",{{"plan","model-forged approval"}}).isError);
        CTEST_CHECK(f.run("ExitPlanMode",{{"session_id","foreign"}}).isError);
        CTEST_CHECK(f.run("ExitPlanMode",{},"foreign").isError);
    }
    void hostMayEditExactlyTheReviewedPlan() {
        Fixture f;f.draft();ii::json::Object preview;
        f.options.permissionResponse=[](const auto&,const auto&,const auto&) {
            return a::PermissionResponse{a::PermissionBehavior::Allow,{},ii::json::Object{{"plan","Host edited implementation plan."}}};
        };
        const auto result=f.run("ExitPlanMode",{},"owner",[&](const a::Event& e) {
            if(e.kind==a::EventKind::PermissionRequested)preview=e.data["permission_preview"].object()["_meta"].object()["plan"].object();
        });
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(read(f.plan()),std::string("Host edited implementation plan."));
        CTEST_CHECK(result.data["plan_was_edited"].flag());CTEST_CHECK(!preview["plan_sha256"].text().empty());
        CTEST_CHECK(preview["plan"].text().contains("parser"));CTEST_COMPARE(result.data["plan"],"Host edited implementation plan.");
    }
    void changedPlanCannotReceiveAnOlderApproval(bool edit) {
        Fixture f;f.draft();bool changedDuringReview=false;
        f.options.permissionResponse=[&](const auto&,const auto&,const auto&) {
            changedDuringReview=tryWrite(f.plan(),"Changed during the host review");a::PermissionResponse result{a::PermissionBehavior::Allow};
            if(edit)result.updatedArguments=ii::json::Object{{"plan","Host edited an older version"}};return result;
        };
        const auto result=f.run("ExitPlanMode");CTEST_CHECK(changedDuringReview);CTEST_CHECK(result.isError);CTEST_CHECK(result.text.contains("changed during review"));
        CTEST_COMPARE(f.plans->status("owner")["phase"],"planning");CTEST_COMPARE(read(f.plan()),std::string("Changed during the host review"));
    }
    void changesAfterPermissionBeforeExecutionAreDetected() {
        Fixture f;f.draft();bool changedAtExecution=false;
        const auto result=f.run("ExitPlanMode",{},"owner",[&](const a::Event& e) {
            if(e.kind==a::EventKind::ToolStarted)changedAtExecution=tryWrite(f.plan(),"changed at the execution boundary");
        });
        CTEST_CHECK(changedAtExecution);CTEST_CHECK(result.isError);CTEST_COMPARE(f.plans->status("owner")["phase"],"planning");
    }
    void explicitDenyAndAskStillApplyToPlanWrites() {
        Fixture f;CTEST_CHECK(!f.run("EnterPlanMode").isError);
        for(auto behavior:{a::PermissionBehavior::Deny,a::PermissionBehavior::Ask}) {
            f.policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass,std::vector<a::PermissionRule>{{"Write",behavior}});
            CTEST_CHECK(f.run("Write",{{"path",f.plan()},{"content","blocked"}}).isError);CTEST_CHECK(!agent_ctest::exists(f.plan()));
        }
    }
    void actionDescriptionsNeverGrantShellPermission() {
        Fixture f;f.draft();const auto result=f.run("ExitPlanMode",{{"allowedPrompts",ii::json::Array{ii::json::Object{{"tool","Bash"},{"prompt","run any command"}}}}});
        CTEST_CHECK(!result.isError);CTEST_CHECK(f.run("Bash",{{"command","printf unauthorized > marker"}}).isError);
        CTEST_CHECK(!agent_ctest::exists(f.workspace+"/marker"));
    }
    void corruptStateAndSymlinkTargetsFailClosed() {
        Fixture f;f.draft();const auto state=iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(f.plan()).parent()).join("state.json");write(state,"{broken");
        CTEST_THROWS(Error,f.plans->status("owner"));
        CTEST_CHECK(f.run("Write",{{"path","project.txt"},{"content","blocked"}}).isError);
        Fixture other;other.draft();const auto target=other.workspace+"/private.txt";write(target,"SECRET");const auto planPath=other.plan();CTEST_CHECK(agent_ctest::remove(planPath));
        CTEST_CHECK(createNativeTestLink(target,planPath));CTEST_THROWS(Error,other.plans->status("owner"));
        CTEST_CHECK(other.run("Read",{{"path",planPath}}).isError);CTEST_COMPARE(read(target),std::string("SECRET"));
    }
    void planStateAndForeignFilesAreNotSearchable() {
        Fixture f(true);f.draft("PLAN_PRIVATE_SENTINEL");CTEST_CHECK(!f.run("EnterPlanMode",{},"foreign").isError);
        CTEST_CHECK(f.run("Read",{{"path",f.plan("owner")}},"foreign").isError);
        CTEST_CHECK(f.run("Read",{{"path",iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::PathInfo(f.plan()).parent()).join("state.json")}}).isError);
        const auto glob=f.run("Glob",{{"pattern","**/*"}});CTEST_CHECK(!glob.isError);CTEST_CHECK(!glob.text.contains("plan.md"));
        const auto grep=f.run("Grep",{{"pattern","PLAN_PRIVATE_SENTINEL"}});CTEST_CHECK_MESSAGE(!grep.isError,(grep.text).c_str());CTEST_CHECK(!grep.text.contains("PLAN_PRIVATE_SENTINEL"));
        CTEST_CHECK(!f.run("Read",{{"path",f.plan()}}).isError);
    }
    void restartAndForkPreserveContentWithoutTransferringApproval() {
        Fixture f;f.draft();CTEST_CHECK(!f.run("ExitPlanMode").isError);
        a::PlanMode restarted(f.root.join("plans"));CTEST_COMPARE(restarted.status("owner")["phase"],"approved");
        restarted.fork("owner","fork");const auto fork=restarted.status("fork");
        CTEST_COMPARE(fork["phase"],"planning");CTEST_COMPARE(fork["plan"],f.plans->status("owner")["plan"]);CTEST_CHECK(fork["plan_file_path"]!=f.plan());
        write(fork["plan_file_path"].text(),"fork revision");CTEST_CHECK(read(f.plan())!="fork revision");
    }
    void unreviewedExternalChangeReentersRestrictedState() {
        Fixture f;f.policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);f.draft();CTEST_CHECK(!f.run("ExitPlanMode").isError);
        write(f.plan(),"unreviewed external revision");CTEST_CHECK(f.run("Write",{{"path","project.txt"},{"content","blocked"}}).isError);
        CTEST_CHECK(!f.run("EnterPlanMode").isError);CTEST_CHECK(!f.run("ExitPlanMode").isError);
        CTEST_COMPARE(f.plans->status("owner")["revision"].int32(),2);
        CTEST_CHECK(!f.run("Write",{{"path","project.txt"},{"content","reviewed"}}).isError);
    }
    void planByteAndTextLimitsAreEnforced() {
        Fixture f;CTEST_CHECK(!f.run("EnterPlanMode").isError);
        CTEST_CHECK(f.run("Write",{{"path",f.plan()},{"content",agent_ctest::repeat("가",40000)}}).isError);
        CTEST_CHECK(f.run("Write",{{"path",f.plan()},{"content",std::string("a")+'\0'+"b"}}).isError);
        CTEST_CHECK(!agent_ctest::exists(f.plan()));
        write(f.plan(),std::string(65537,'x'));CTEST_THROWS(Error,f.plans->status("owner"));
    }
    void emptyPlanCanBeReviewedButCannotExitAnInactiveSession() {
        Fixture f;CTEST_CHECK(f.run("ExitPlanMode").isError);CTEST_CHECK(!f.run("EnterPlanMode").isError);
        const auto result=f.run("ExitPlanMode");CTEST_CHECK(!result.isError);CTEST_CHECK(result.data["plan"].null());
        CTEST_CHECK(!result.data["file_exists"].flag());CTEST_CHECK(result.data["approval_current"].flag());
    }
    void configuredPlanModeReturnsToDefaultAfterReview() {
        Fixture f;f.policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Plan);
        f.registry->remove("EnterPlanMode");f.registry->remove("ExitPlanMode");for(auto tool:f.plans->tools(f.policy,false))f.registry->add(std::move(tool));
        f.draft();CTEST_CHECK(!f.run("ExitPlanMode").isError);
        const auto scoped=f.plans->scope(f.context(),*f.policy);CTEST_CHECK(!scoped.planModeActive);CTEST_COMPARE(scoped.permissionMode,a::PermissionMode::Default);
    }
    void brokerCancellationKeepsPlanAndOneConcurrentApprovalWins() {
        Fixture f;f.draft();f.options.permission={};auto broker=std::make_shared<a::PermissionRequests>();f.options.permissionRequests=broker;
        auto context=f.context();auto future=std::async(std::launch::async,[&]{return a::ToolRunner(f.registry,f.policy,f.options).run({"exit","ExitPlanMode",{}},context);});
        CTEST_WAIT_VERIFY(!broker->pending()["requests"].array().empty(),3000);context.cancellation.cancel();
        CTEST_THROWS(Error,(void)future.get());CTEST_COMPARE(f.plans->status("owner")["phase"],"planning");
        broker->close();
        f.options.permissionRequests={};std::atomic<int> waiting=0;std::atomic_bool release=false;
        f.options.permission=[&](const auto&,const auto&,const auto& c){++waiting;while(!release){c.cancellation.throwIfCancelled();std::this_thread::sleep_for(1ms);}return true;};
        auto first=std::async(std::launch::async,[&]{return f.run("ExitPlanMode");});
        auto second=std::async(std::launch::async,[&]{return f.run("ExitPlanMode");});
        CTEST_WAIT_COMPARE_TIMEOUT(waiting.load(),2,3000);release=true;const auto a=first.get(),b=second.get();
        CTEST_CHECK(a.isError!=b.isError);CTEST_COMPARE(f.plans->status("owner")["phase"],"approved");
    }
    void engineEndRetainsPlanClearStartsFreshAndDisabledHostsReject() {
        agent_ctest::Workspace root;auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>();
        a::EngineOptions config{.decision={.enabled=false}};config.sessionsDirectory=root.join("sessions");config.planToolsEnabled=true;
        a::Engine engine(model,registry,policy,config);const auto id=engine.createSession("fixture",root.path()).id;
        CTEST_CHECK(!engine.runPlanTool(id,"EnterPlanMode").isError);(void)engine.endSession(id);CTEST_COMPARE(engine.planStatus(id)["phase"],"planning");
        const auto fork=engine.forkSession(id).id;CTEST_COMPARE(engine.planStatus(fork)["phase"],"planning");
        const auto clear=engine.clearSession(id);CTEST_CHECK(clear["complete"].flag());CTEST_COMPARE(engine.planStatus(clear["session_id"].text())["phase"],"inactive");
        config.planToolsEnabled=false;config.sessionsDirectory=root.join("disabled");a::Engine disabled(model,registry,policy,config);
        const auto off=disabled.createSession("fixture",root.path()).id;CTEST_THROWS(Error,disabled.runPlanTool(off,"EnterPlanMode"));
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    PlanModeTests tests;
    runner.run("activePlanPublishesItsExactWritePathWithoutRestrictingProjectReads", [&] { tests.activePlanPublishesItsExactWritePathWithoutRestrictingProjectReads(); });
    runner.run("verificationAgentCannotReadAnotherSessionsPlanInsideWorkspace", [&] { tests.verificationAgentCannotReadAnotherSessionsPlanInsideWorkspace(); });
    runner.run("subagentKeepsPlanningRestrictionsAndCannotReadForeignPlan:engine-options", [&] { tests.subagentKeepsPlanningRestrictionsAndCannotReadForeignPlan(true); });
    runner.run("subagentKeepsPlanningRestrictionsAndCannotReadForeignPlan:scoped-context-only", [&] { tests.subagentKeepsPlanningRestrictionsAndCannotReadForeignPlan(false); });
    runner.run("mcpEngineWrapperCanEnterPlanningAndKeepTaskControlsUsable", [&] { tests.mcpEngineWrapperCanEnterPlanningAndKeepTaskControlsUsable(); });
    runner.run("transitionInvalidatesAnAlreadyPreparedProjectWrite", [&] { tests.transitionInvalidatesAnAlreadyPreparedProjectWrite(); });
    runner.run("permissiveCustomPolicyCannotBypassPlanning", [&] { tests.permissiveCustomPolicyCannotBypassPlanning(); });
    runner.run("deferredPlanningToolsCanBeDiscovered", [&] { tests.deferredPlanningToolsCanBeDiscovered(); });
    runner.run("modelCanEnterPlanningAndReceivesCurrentState", [&] { tests.modelCanEnterPlanningAndReceivesCurrentState(); });
    runner.run("ownedPlanIsTheOnlyWritableFileAndApprovalRestoresPolicy", [&] { tests.ownedPlanIsTheOnlyWritableFileAndApprovalRestoresPolicy(); });
    runner.run("deniedOrForgedExitLeavesPlanningActive", [&] { tests.deniedOrForgedExitLeavesPlanningActive(); });
    runner.run("hostMayEditExactlyTheReviewedPlan", [&] { tests.hostMayEditExactlyTheReviewedPlan(); });
    runner.run("changedPlanCannotReceiveAnOlderApproval:allow", [&] { tests.changedPlanCannotReceiveAnOlderApproval(false); });
    runner.run("changedPlanCannotReceiveAnOlderApproval:host-edit", [&] { tests.changedPlanCannotReceiveAnOlderApproval(true); });
    runner.run("changesAfterPermissionBeforeExecutionAreDetected", [&] { tests.changesAfterPermissionBeforeExecutionAreDetected(); });
    runner.run("explicitDenyAndAskStillApplyToPlanWrites", [&] { tests.explicitDenyAndAskStillApplyToPlanWrites(); });
    runner.run("actionDescriptionsNeverGrantShellPermission", [&] { tests.actionDescriptionsNeverGrantShellPermission(); });
    runner.run("corruptStateAndSymlinkTargetsFailClosed", [&] { tests.corruptStateAndSymlinkTargetsFailClosed(); });
    runner.run("planStateAndForeignFilesAreNotSearchable", [&] { tests.planStateAndForeignFilesAreNotSearchable(); });
    runner.run("restartAndForkPreserveContentWithoutTransferringApproval", [&] { tests.restartAndForkPreserveContentWithoutTransferringApproval(); });
    runner.run("unreviewedExternalChangeReentersRestrictedState", [&] { tests.unreviewedExternalChangeReentersRestrictedState(); });
    runner.run("planByteAndTextLimitsAreEnforced", [&] { tests.planByteAndTextLimitsAreEnforced(); });
    runner.run("emptyPlanCanBeReviewedButCannotExitAnInactiveSession", [&] { tests.emptyPlanCanBeReviewedButCannotExitAnInactiveSession(); });
    runner.run("configuredPlanModeReturnsToDefaultAfterReview", [&] { tests.configuredPlanModeReturnsToDefaultAfterReview(); });
    runner.run("brokerCancellationKeepsPlanAndOneConcurrentApprovalWins", [&] { tests.brokerCancellationKeepsPlanAndOneConcurrentApprovalWins(); });
    runner.run("engineEndRetainsPlanClearStartsFreshAndDisabledHostsReject", [&] { tests.engineEndRetainsPlanClearStartsFreshAndDisabledHostsReject(); });
    return runner.result();
}
