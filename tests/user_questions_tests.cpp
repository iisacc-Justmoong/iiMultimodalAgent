#include "NativeFixture.h"
#include <iiJson/Document.h>
#include <string>
#include <string_view>
#include <vector>
#include <memory>
#include <iiMultimodalAgent/agent/Engine.h>
#include <iiMultimodalAgent/agent/PermissionRequests.h>
#include <iiMultimodalAgent/agent/McpServer.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include <future>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
ii::json::Object question() {
    return {{"questions",ii::json::Array{ii::json::Object{{"question","Which renderer?"},{"header","Renderer"},
        {"options",ii::json::Array{ii::json::Object{{"label","Desktop"},{"description","Native UI"},{"preview","**Desktop**"}},
            ii::json::Object{{"label","Web"},{"description","Browser UI"}}}},{"multiSelect",false}}}}};
}
class Model final:public a::Model {
public:
    int turn=0;std::vector<a::ModelRequest> requests;
    std::function<a::ModelReply(const a::ModelRequest&)> reply;
    a::ModelReply generate(const a::ModelRequest& r,const CancellationToken&,const TextCallback&)override {
        if(reply){requests.push_back(r);++turn;return reply(r);}
        requests.push_back(r);if(++turn==1)return {{},{{"question","AskUserQuestion",question()}}};
        return {r.messages.back().text,{}};
    }
};
struct Fixture {
    agent_ctest::Workspace root;std::shared_ptr<a::ToolRegistry> registry=std::make_shared<a::ToolRegistry>();
    std::shared_ptr<const a::PermissionPolicy> policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass);
    a::ToolRunnerOptions options;a::ToolContext context{"owner","run",root.path(),root.join("artifacts")};
    explicit Fixture(std::string format="markdown") {registry->add(a::userQuestionTool({false,format}));}
    a::ToolResult run(ii::json::Object args=question(),a::EventCallback event={}) {
        return a::ToolRunner(registry,policy,options).run({"call","AskUserQuestion",args},context,event);
    }
    void answer(ii::json::Object answers={{"Which renderer?","Desktop"}},ii::json::Object annotations={}) {
        options.permissionResponse=[=](const auto& call,const auto&,const auto&) {
            auto args=call.arguments;args["answers"]=answers;if(!annotations.empty())args["annotations"]=annotations;
            return a::PermissionResponse{a::PermissionBehavior::Allow,{},args};
        };
    }
};
}
class UserQuestionsTests final {
public:
    void deferredQuestionsAreDiscoveredAndResumeWithTheAnswer() {
        agent_ctest::Workspace root;auto model=std::make_shared<Model>();a::EngineOptions config{.decision={.enabled=false}};config.sessionsDirectory=root.join("sessions");
        config.userQuestionsEnabled=true;config.projectContext.enabled=false;config.compaction.automatic=false;config.skills.enabled=false;
        config.permissionResponse=[](const auto& call,const auto&,const auto&){auto args=call.arguments;args["answers"]=ii::json::Object{{"Which renderer?","discovered"}};return a::PermissionResponse{a::PermissionBehavior::Allow,{},args};};
        model->reply=[raw=model.get()](const auto& r)->a::ModelReply {
            if(raw->turn==1)return {{},{{"search","ToolSearch",{{"query","select:AskUserQuestion"}}}}};
            if(raw->turn==2)return {{},{{"ask","AskUserQuestion",question()}}};return {r.messages.back().text,{}};
        };
        a::Engine engine(model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(),config);
        auto id=engine.createSession("fixture",root.path()).id;const auto result=engine.run({id,"Clarify UI requirements"}).result.get();
        CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_CHECK(result.text.contains("discovered"));
        auto has=[](const auto& r){return std::any_of(r.tools.begin(),r.tools.end(),[](const auto& t){return t.name=="AskUserQuestion";});};
        CTEST_CHECK(!has(model->requests.front()));CTEST_CHECK(has(model->requests[1]));
        const auto fork=engine.forkSession(id);CTEST_CHECK(std::any_of(fork.messages.begin(),fork.messages.end(),[](const auto& m){return m.role==a::MessageRole::Tool&&m.text.contains("discovered");}));
    }
    void missingResponseAndDontAskNeverInventAnAnswer() {
        Fixture f;CTEST_CHECK(f.run().isError);f.options.permission=[](const auto&,const auto&,const auto&){return true;};
        auto skipped=f.run();CTEST_CHECK(!skipped.isError);CTEST_CHECK(skipped.data["answers"].object().empty());
        f.policy=std::make_shared<a::RulePolicy>(a::PermissionMode::DontAsk);int called=0;
        f.options.permission=[&](const auto&,const auto&,const auto&){++called;return true;};
        CTEST_CHECK(f.run().isError);CTEST_COMPARE(called,0);
        f.policy=std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass,std::vector<a::PermissionRule>{{"AskUserQuestion",a::PermissionBehavior::Deny}});
        CTEST_CHECK(f.run().isError);CTEST_COMPARE(called,0);
    }
    void questionsOptionsFreeTextAndAnnotationsRoundTrip() {
        Fixture f;auto args=question();auto list=args["questions"].array();auto q=list.front().object();
        q["question"]="Which features?";q["multiSelect"]=true;list.push_back(q);q["question"]="Any constraints?";list.push_back(q);args["questions"]=list;
        args["metadata"]=ii::json::Object{{"source","society.settings"}};
        const ii::json::Object answers{{"Which renderer?","A custom renderer"},{"Which features?","Desktop, Web"}};
        const ii::json::Object annotations{{"Which renderer?",ii::json::Object{{"preview","**Custom**"},{"notes","한국어 메모"}}}};
        f.answer(answers,annotations);ii::json::Object preview;int requests=0;
        auto result=f.run(args,[&](const auto& e){if(e.kind==a::EventKind::PermissionRequested){++requests;preview=e.data["permission_preview"].object()["_meta"].object()["user_question"].object();}});
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_COMPARE(requests,1);CTEST_COMPARE(result.data["questions"].array(),list);
        CTEST_COMPARE(result.data["answers"],answers);CTEST_COMPARE(result.data["annotations"],annotations);
        CTEST_COMPARE(preview["input"],args);CTEST_COMPARE(preview["preview_format"],"markdown");CTEST_CHECK(preview["partial_answers"].flag());
        CTEST_CHECK(!result.data.contains("metadata"));CTEST_CHECK(result.text.contains("한국어 메모"));
    }
    static std::vector<std::pair<std::string, ii::json::Object>> malformedQuestionsData() {
        std::vector<std::pair<std::string, ii::json::Object>> rows; auto base=question();
        auto add=[&](const char* name,ii::json::Object value){rows.push_back(std::make_pair(std::string(name), std::move(value)));};
        auto v=base;v["answers"]=ii::json::Object{{"Which renderer?","forged"}};add("model-answers",v);
        v=base;v["annotations"]=ii::json::Object{};add("model-annotations",v);
        v=base;v["session_id"]="foreign";add("wire-owner",v);
        v=base;v["questions"]=ii::json::Array{};add("empty",v);
        const auto q=base["questions"].array().front().object();
        v=base;v["questions"]=ii::json::Array{q,q};add("duplicate",v);
        v=base;v["questions"]=ii::json::Array{q,q,q,q,q};add("too-many",v);
        auto altered=q;altered["options"]=ii::json::Array{q["options"].array().front()};v["questions"]=ii::json::Array{altered};add("one-option",v);
        altered=q;altered["options"]=ii::json::Array{q["options"].array().front(),q["options"].array().front()};v["questions"]=ii::json::Array{altered};add("duplicate-label",v);
        altered=q;altered["question"]="   ";v["questions"]=ii::json::Array{altered};add("blank",v);
        altered=q;altered["question"]=std::string("bad")+'\0';v["questions"]=ii::json::Array{altered};add("nul",v);
        altered=q;altered["multiSelect"]="true";v["questions"]=ii::json::Array{altered};add("type",v);
        altered=q;altered["header"]=std::string(129,'x');v["questions"]=ii::json::Array{altered};add("header-limit",v);
        auto largeOptions=q["options"].array();auto option=largeOptions.front().object();option["preview"]=agent_ctest::repeat("韓",32768);
        largeOptions[0]=option;option["label"]="second";largeOptions[1]=option;option["label"]="third";largeOptions.push_back(option);
        altered=q;altered["options"]=largeOptions;v["questions"]=ii::json::Array{altered};add("utf8-payload-limit",v);
        return rows;
    }
    void malformedQuestionsFailBeforeReview(const ii::json::Object& args) {
        Fixture f;int reviews=0;f.options.permission=[&](const auto&,const auto&,const auto&){++reviews;return true;};
        CTEST_CHECK(f.run(args).isError);CTEST_COMPARE(reviews,0);
    }
    static std::vector<std::string> hostResponseChanges() {
        return {"question", "options", "metadata", "missing-questions", "unknown-answer", "unknown-annotation", "answer-type"};
    }
    void hostResponseCannotReplaceQuestionsOrInjectUnknownAnswers(const std::string& change) {
        Fixture f;f.options.permissionResponse=[&](const auto& call,const auto&,const auto&) {
            auto args=call.arguments;args["answers"]=ii::json::Object{{"Which renderer?","Desktop"}};
            if(change=="metadata")args["metadata"]=ii::json::Object{{"source","altered"}};
            else if(change=="missing-questions")args.erase("questions");
            else if(change=="unknown-answer")args["answers"]=ii::json::Object{{"unasked","fake"}};
            else if(change=="unknown-annotation")args["annotations"]=ii::json::Object{{"unasked",ii::json::Object{{"notes","fake"}}}};
            else if(change=="answer-type")args["answers"]=ii::json::Object{{"Which renderer?",ii::json::Array{"Desktop","Web"}}};
            else {auto q=args["questions"].array().front().object();q[change]=change=="question"?ii::json::Item("Different?"):ii::json::Item(ii::json::Array{});args["questions"]=ii::json::Array{q};}
            return a::PermissionResponse{a::PermissionBehavior::Allow,{},args};
        };
        int started=0;const auto result=f.run(question(),[&](const auto& e){if(e.kind==a::EventKind::ToolStarted)++started;});
        CTEST_CHECK(result.isError);CTEST_COMPARE(started,0);
    }
    void htmlValidationIsAnIntentCheckNotASanitizer() {
        CTEST_THROWS(Error,a::userQuestionTool({false,"xml"}));Fixture f("html");f.answer();
        auto args=question();auto q=args["questions"].array().front().object();auto opts=q["options"].array();auto opt=opts.front().object();
        for(auto preview:{"plain text","<script>x</script>","<style>p{}</style>","<!DOCTYPE html><p>x</p>","<BODY><p>x</p></BODY>"}) {
            opt["preview"]=preview;opts[0]=opt;q["options"]=opts;args["questions"]=ii::json::Array{q};CTEST_CHECK(f.run(args).isError);
        }
        opt["preview"]="<div onclick='untrusted()'>Render only after host sanitization</div>";opts[0]=opt;q["options"]=opts;args["questions"]=ii::json::Array{q};
        CTEST_CHECK(!f.run(args).isError);f.answer({{"Which renderer?","Desktop"}},{{"Which renderer?",ii::json::Object{{"preview","<script>x</script>"}}}});CTEST_CHECK(f.run(args).isError);
    }
    void beforeToolCannotForgeAnswersButPermissionRequestHookCanRespond() {
        Fixture f;f.options.hooks={[](const auto& input,const auto&) {
            a::HookResult result;if(input.kind==a::HookKind::BeforeTool){auto args=input.call.arguments;args["answers"]=ii::json::Object{{"Which renderer?","fake"}};result.updatedArguments=args;}return result;
        }};CTEST_CHECK(f.run().isError);
        f.options.hooks={[](const auto& input,const auto&) {
            a::HookResult result;if(input.kind==a::HookKind::PermissionRequest){auto args=input.call.arguments;args["answers"]=ii::json::Object{{"Which renderer?","host-hook"}};
                result.permissionResponse=a::PermissionResponse{a::PermissionBehavior::Allow,{},args};}return result;
        }};
        auto result=f.run();CTEST_CHECK(!result.isError);CTEST_COMPARE(result.data["answers"].object()["Which renderer?"],"host-hook");
        f.context.verificationAgent=true;CTEST_CHECK(f.run().isError);
    }
    void channelAnswerIsOwnedAndReplayCannotChangeIt() {
        Fixture f;auto channel=std::make_shared<a::PermissionRequests>();f.options.permissionRequests=channel;a::PermissionRequests foreign;
        std::string id;ii::json::Object response;bool resolved=false, ownerMatches=false, foreignRejected=false, accepted=false;
        auto result=f.run(question(),[&](const auto& e) {
            if(e.kind==a::EventKind::PermissionRequested) {
                id=e.data["request_id"].text();ownerMatches=(e.data["session_id"]=="owner");
                auto args=question();args["answers"]=ii::json::Object{{"Which renderer?","channel"}};response={{"behavior","allow"},{"updatedInput",args}};
                try { (void)foreign.respond(id,response); } catch (const Error&) { foreignRejected=true; }
                accepted=channel->respond(id,response)["accepted"].flag();
            }
            if(e.kind==a::EventKind::PermissionResolved)resolved=true;
        });
        CTEST_CHECK_MESSAGE(!result.isError,(result.text).c_str());CTEST_CHECK(ownerMatches);CTEST_CHECK(foreignRejected);CTEST_CHECK(accepted);CTEST_CHECK(resolved);CTEST_COMPARE(result.data["answers"].object()["Which renderer?"],"channel");
        CTEST_CHECK(channel->pending()["requests"].array().empty());CTEST_CHECK(channel->respond(id,response)["accepted"].flag());
        CTEST_THROWS(Error,channel->respond(id,{{"behavior","deny"}}));
    }
    void expiredAndCancelledQuestionsCannotComplete() {
        Fixture f;a::PermissionRequestsOptions limits;limits.timeoutMs=25;auto channel=std::make_shared<a::PermissionRequests>(limits);f.options.permissionRequests=channel;
        std::string id;std::string status;auto observe=[&](const auto& e){if(e.kind==a::EventKind::PermissionRequested)id=e.data["request_id"].text();if(e.kind==a::EventKind::PermissionResolved)status=e.data["status"].text();};
        CTEST_CHECK(f.run(question(),observe).isError);CTEST_COMPARE(status,"expired");CTEST_CHECK(!channel->respond(id,{{"behavior","allow"}})["accepted"].flag());
        f.context.cancellation=CancellationToken{};
        CTEST_THROWS(Error,f.run(question(),[&](const auto& e){observe(e);if(e.kind==a::EventKind::PermissionRequested)f.context.cancellation.cancel();}));
        CTEST_CHECK(channel->pending()["requests"].array().empty());CTEST_CHECK(!channel->respond(id,{{"behavior","allow"}})["accepted"].flag());
    }
    void disabledEngineAndReservedIdentity() {
        agent_ctest::Workspace root;a::EngineOptions config{.decision={.enabled=false}};config.sessionsDirectory=root.join("sessions");
        auto model=std::make_shared<Model>();auto registry=std::make_shared<a::ToolRegistry>();auto policy=std::make_shared<a::RulePolicy>();
        a::Engine disabled(model,registry,policy,config);CTEST_CHECK(!disabled.userQuestionTool());const auto id=disabled.createSession("fixture",root.path()).id;
        CTEST_THROWS(Error,disabled.runQuestionTool(id,question()));
        config.userQuestionsEnabled=true;registry->add(a::userQuestionTool());CTEST_THROWS(Error,a::Engine(model,registry,policy,config));
    }
    void endingSessionCancelsAQuestionAndPlanCanContinueAfterAnswer() {
        agent_ctest::Workspace root;a::EngineOptions config{.decision={.enabled=false}};config.sessionsDirectory=root.join("sessions");config.userQuestionsEnabled=true;config.planToolsEnabled=true;
        config.permissionRequests=std::make_shared<a::PermissionRequests>();config.projectContext.enabled=false;config.skills.enabled=false;
        a::Engine engine(std::make_shared<Model>(),std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),config);
        const auto id=engine.createSession("fixture",root.path()).id;CTEST_CHECK(!engine.runPlanTool(id,"EnterPlanMode").isError);
        auto answered=engine.runQuestionTool(id,question(),{},[&](const auto& e) {
            if(e.kind==a::EventKind::PermissionRequested){auto args=question();args["answers"]=ii::json::Object{{"Which renderer?","Desktop"}};
                config.permissionRequests->respond(e.data["request_id"].text(),{{"behavior","allow"},{"updatedInput",args}});}
        });CTEST_CHECK(!answered.isError);CTEST_COMPARE(engine.planStatus(id)["phase"],"planning");
        auto pending=std::async(std::launch::async,[&]{return engine.runQuestionTool(id,question());});
        CTEST_WAIT_VERIFY(!config.permissionRequests->pending()["requests"].array().empty(),3000);
        (void)engine.endSession(id);CTEST_THROWS(Error,(void)pending.get());CTEST_CHECK(config.permissionRequests->pending()["requests"].array().empty());
    }
    void modelConsumesTrustedHostAnswer() {
        agent_ctest::Workspace root;auto model=std::make_shared<Model>();a::EngineOptions config{.decision={.enabled=false}};config.sessionsDirectory=root.join("sessions");
        config.projectContext.enabled=false;config.compaction.automatic=false;config.skills.enabled=false;
        config.userQuestionsEnabled=true;config.userQuestions.deferred=false;
        int reviews=0;config.permissionResponse=[&](const auto& call,const auto&,const auto&) {
            ++reviews;auto args=call.arguments;args["answers"]=ii::json::Object{{"Which renderer?","HOST_QT"}};
            return a::PermissionResponse{a::PermissionBehavior::Allow,{},args};
        };
        a::Engine engine(model,std::make_shared<a::ToolRegistry>(),std::make_shared<a::RulePolicy>(a::PermissionMode::Bypass),config);
        const auto id=engine.createSession("fixture",root.path()).id;
        const auto result=engine.run({id,"Ask which renderer to use"}).result.get();
        CTEST_COMPARE(result.status,a::RunStatus::Completed);CTEST_CHECK_MESSAGE(result.text.contains("HOST_QT"),(result.text).c_str());CTEST_COMPARE(reviews,1);
        CTEST_CHECK(!model->requests.back().messages.back().isError);
    }
};
int main(int argc, char** argv)
{
    
    if (argc > 2) { std::cerr << "Expected a case name" << std::endl; return 1; }
    const std::string_view selection = argc == 2 ? argv[1] : "";
    const bool malformedRows = selection == "malformedQuestionsFailBeforeReview";
    const bool responseRows = selection == "hostResponseCannotReplaceQuestionsOrInjectUnknownAnswers";
    const bool onlyRows = malformedRows || responseRows;
    agent_ctest::CTestRunner runner(onlyRows ? std::string_view{} : selection);
    UserQuestionsTests tests;
    if (!onlyRows)
        runner.run("deferredQuestionsAreDiscoveredAndResumeWithTheAnswer", [&] { tests.deferredQuestionsAreDiscoveredAndResumeWithTheAnswer(); });
    if (!onlyRows)
        runner.run("missingResponseAndDontAskNeverInventAnAnswer", [&] { tests.missingResponseAndDontAskNeverInventAnAnswer(); });
    if (!onlyRows)
        runner.run("questionsOptionsFreeTextAndAnnotationsRoundTrip", [&] { tests.questionsOptionsFreeTextAndAnnotationsRoundTrip(); });
    if (!responseRows) for (const auto& row : tests.malformedQuestionsData()) {
        const auto name = std::string("malformedQuestionsFailBeforeReview:") + row.first;
        runner.run(name, [&] { tests.malformedQuestionsFailBeforeReview(row.second); });
    }
    if (!malformedRows) for (const auto& row : tests.hostResponseChanges()) {
        const auto name = std::string("hostResponseCannotReplaceQuestionsOrInjectUnknownAnswers:") + row;
        runner.run(name, [&] { tests.hostResponseCannotReplaceQuestionsOrInjectUnknownAnswers(row); });
    }
    if (!onlyRows)
        runner.run("htmlValidationIsAnIntentCheckNotASanitizer", [&] { tests.htmlValidationIsAnIntentCheckNotASanitizer(); });
    if (!onlyRows)
        runner.run("beforeToolCannotForgeAnswersButPermissionRequestHookCanRespond", [&] { tests.beforeToolCannotForgeAnswersButPermissionRequestHookCanRespond(); });
    if (!onlyRows)
        runner.run("channelAnswerIsOwnedAndReplayCannotChangeIt", [&] { tests.channelAnswerIsOwnedAndReplayCannotChangeIt(); });
    if (!onlyRows)
        runner.run("expiredAndCancelledQuestionsCannotComplete", [&] { tests.expiredAndCancelledQuestionsCannotComplete(); });
    if (!onlyRows)
        runner.run("disabledEngineAndReservedIdentity", [&] { tests.disabledEngineAndReservedIdentity(); });
    if (!onlyRows)
        runner.run("endingSessionCancelsAQuestionAndPlanCanContinueAfterAnswer", [&] { tests.endingSessionCancelsAQuestionAndPlanCanContinueAfterAnswer(); });
    if (!onlyRows)
        runner.run("modelConsumesTrustedHostAnswer", [&] { tests.modelConsumesTrustedHostAnswer(); });
    return runner.result();
}
