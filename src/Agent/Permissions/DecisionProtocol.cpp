#include <algorithm>
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <set>
#include <cstdint>
#include <iiMultimodalAgent/agent/DecisionProtocol.h>
#include <iiMultimodalAgent/agent/Procedures.h>
#include <iiMultimodalAgent/Inference.h>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace iiMultimodalAgent::agent {
namespace {
void require(bool ok,const std::string& text){if(!ok)throw Error(ErrorCode::InvalidArgument,text);}
void fields(const ii::json::Object& object,const std::vector<std::string>& allowed){for(auto i=object.begin();i!=object.end();++i)require(std::ranges::contains(allowed, i->first),"Unknown decision field: "+i->first);}
std::string decimal(long double value){std::ostringstream out;out.imbue(std::locale::classic());out<<std::setprecision(std::numeric_limits<long double>::max_digits10)<<value;return std::string(out.str());}
long double number(const ii::json::Item& value,bool log=false){
    if(log&&value.is_text()&&value.text()=="-inf")return -std::numeric_limits<long double>::infinity();
    long double result;
    if(value.is_number())result=value.number();
    else {require(value.is_text()&&value.text().size()<=128,"Decision quantity must be a number or decimal string");
        std::istringstream in(value.text());in.imbue(std::locale::classic());in>>result;require(bool(in),"Invalid decision quantity");in>>std::ws;require(in.eof(),"Invalid decision quantity suffix");}
    require(std::isfinite(result),"Decision quantities must be finite");return result;
}
ii::json::Array observations(const iiDecision::Context& context){ii::json::Array a;for(const auto& o:context.observations)a.push_back(ii::json::Object{{"key",std::string(o.key)},{"value",std::string(o.value)}});return a;}
iiDecision::Context evidence(const ii::json::Item& value){
    require(value.is_array()&&value.array().size()<=64,"Evidence must contain at most 64 observations");iiDecision::Context c;
    for(const auto& entry:value.array()){require(entry.is_object(),"Evidence observation must be an object");auto o=entry.object();fields(o,{"key","value"});
        require(o["key"].is_text()&&o["value"].is_text()&&!o["key"].text().empty()&&o["key"].text().size()<=1024&&o["value"].text().size()<=4096,"Invalid evidence observation");
        c.observations.push_back({o["key"].text(),o["value"].text()});}return c;
}
ii::json::Object jsonInput(const DecisionInput& input){
    ii::json::Array estimates;
    for(const auto& e:input.estimates){ii::json::Object value{{"candidate_id",std::string(e.candidateId)},{"success_gain",decimal(e.successGain)},{"failure_loss",decimal(e.failureLoss)},{"cost",decimal(e.cost)}};
        if(e.successProbability)value["success_probability"]=decimal(*e.successProbability);
        if(!e.states.empty()){ii::json::Array states;for(const auto& s:e.states)states.push_back(ii::json::Object{{"outcome",std::string(s.candidate_id)},{"observations",observations({s.observations})},{"log_weight",decimal(s.log_weight)}});value["states"]=states;}
        estimates.push_back(value);}
    return {{"value_unit",std::string(input.valueUnit)},{"estimates",estimates},{"evidence",observations(input.evidence)}};
}
DecisionInput parseInput(const ii::json::Object& o){
    fields(o,{"value_unit","estimates","evidence"});require(o["value_unit"].is_text()&&o["estimates"].is_array()&&o["estimates"].array().size()<=64,"Invalid decision input");DecisionInput input;input.valueUnit=o["value_unit"].text();
    input.evidence=evidence(o.field("evidence").missing()?ii::json::Item(ii::json::Array{}):o["evidence"]);
    for(const auto& entry:o["estimates"].array()){
        require(entry.is_object(),"Estimate must be an object");auto e=entry.object();fields(e,{"candidate_id","success_gain","failure_loss","cost","success_probability","states"});
        require(e["candidate_id"].is_text()&&!e["candidate_id"].text().empty()&&e["candidate_id"].text().size()<=1024,"Estimate candidate ID is required");
        DecisionEstimate estimate;estimate.candidateId=e["candidate_id"].text();estimate.successGain=number(e["success_gain"]);estimate.failureLoss=number(e["failure_loss"]);estimate.cost=number(e["cost"]);
        if(e.contains("success_probability"))estimate.successProbability=number(e["success_probability"]);
        if(e.contains("states")){require(e["states"].is_array()&&e["states"].array().size()<=4096,"Joint states must be a bounded array");
            for(const auto& row:e["states"].array()){require(row.is_object(),"Joint state must be an object");auto s=row.object();fields(s,{"outcome","observations","log_weight"});require(s["outcome"].is_text(),"Joint outcome must be a string");
                estimate.states.push_back({s["outcome"].text(),evidence(s["observations"]).observations,number(s["log_weight"],true)});}}
        input.estimates.push_back(std::move(estimate));
    }return input;
}
}
DecisionOptions decisionOptionsFromJson(const ii::json::Object& o){
    fields(o,{"enabled","min_success_probability","min_expected_value","value_unit","profiles","model_routes"});DecisionOptions options;
    if(o.contains("enabled")){require(o["enabled"].is_boolean(),"Decision enabled must be boolean");options.enabled=o["enabled"].flag();}
    if(o.contains("min_success_probability"))options.minSuccessProbability=number(o["min_success_probability"]);
    if(o.contains("min_expected_value"))options.minExpectedValue=number(o["min_expected_value"]);
    if(o.contains("value_unit")){require(o["value_unit"].is_text(),"Decision value unit must be a string");options.valueUnit=o["value_unit"].text();}
    if(o.contains("profiles"))options.profiles=parseInput({{"value_unit",std::string(options.valueUnit)},{"estimates",o["profiles"]}}).estimates;
    if(o.contains("model_routes")) {
        require(o["model_routes"].is_array()&&o["model_routes"].array().size()<=64,"Invalid model routes");
        for(const auto& value:o["model_routes"].array()) {
            require(value.is_object(),"Model route must be an object");const auto route=value.object();fields(route,{"id","model","modalities"});
            require(route["id"].is_text()&&route["model"].is_text()&&route["modalities"].is_array(),"Invalid model route");
            (void)modelId(route["model"].text());
            Modalities mask=0;
            for(const auto& item:route["modalities"].array()) {
                const auto name=item.text();Modalities bit=0;
                if(name=="text")bit=modality(Modality::Text);else if(name=="image")bit=modality(Modality::Image);
                else if(name=="audio")bit=modality(Modality::Audio);else if(name=="video")bit=modality(Modality::Video);
                require(bit&&!(mask&bit),"Unknown or duplicate route modality");mask|=bit;
            }
            options.modelRoutes.push_back({route["id"].text(),route["model"].text(),mask});
        }
    }
    try {DecisionGate validate(options);if(!options.profiles.empty()){
        std::vector<DecisionCandidate> candidates;for(const auto& e:options.profiles)candidates.push_back({e.candidateId});
        validate.evaluate(candidates,{options.valueUnit,options.profiles,{}});
    }}catch(const std::exception& error){throw Error(ErrorCode::InvalidArgument,std::string(error.what()));}return options;
}
ii::json::Object toJson(const DecisionReport& r){
    ii::json::Array assessments;for(const auto& a:r.assessments){ii::json::Array execution;for(const auto& e:a.inference.execution.records)execution.push_back(ii::json::Object{{"backend",std::string(e.backend_id)},{"completed",e.completed},{"rows",std::int64_t(e.row_count)}});
        assessments.push_back(ii::json::Object{{"candidate_id",std::string(a.candidateId)},{"eligible",a.eligible},{"reason",std::string(a.reason)},
            {"success_probability",a.evaluated?ii::json::Item(decimal(a.successProbability)):ii::json::Item(nullptr)},{"evaluated",a.evaluated},{"expected_gain",decimal(a.expectedGain)},{"expected_loss",decimal(a.expectedLoss)},{"cost",decimal(a.cost)},{"expected_value",decimal(a.expectedValue)},
            {"inference",ii::json::Object{{"engine","iiDecision.ExactDecisionMaker"},{"normalization_error",decimal(a.inference.normalization_error)},{"underflowed_candidates",std::int64_t(a.inference.underflowed_candidates)},
                {"cpu_rows",std::int64_t(a.inference.execution.cpu_rows)},{"execution",execution}}}});}
    return {{"schema","iisacc.decision/1"},{"action",r.execute()?"execute":"defer"},{"selected_candidate_id",std::string(r.selectedCandidateId)},{"value_unit",std::string(r.valueUnit)},{"reason",std::string(r.reason)},{"assessments",assessments}};
}
namespace detail {
bool decisionControl(const ToolDefinition& t){
    const auto source=t.metadata["source"].text();
    return (source=="builtin.subagent"&&std::set<std::string>{"AgentOutput","AgentStop","AgentList","AgentProfiles"}.contains(t.name))
        ||(source=="builtin.shell.control"&&std::set<std::string>{"TaskOutput","TaskStop","ShellTaskList"}.contains(t.name))
        ||(source=="builtin.team"&&std::set<std::string>{"TeamStop","TeamStatus","TeamInbox","TeamWait"}.contains(t.name))
        ||(source=="builtin.hook.output"&&t.name=="StructuredOutput")
        // These native MCP wrappers delegate executable work into Engine,
        // where the same policy evaluates the actual run/tool identity.
        ||std::set<std::string>{"builtin.agent.control","builtin.session.control","builtin.session.fork","builtin.input.control","builtin.subagent.control","builtin.subagent.run","builtin.team.control","builtin.plan.control","builtin.memory.control","builtin.checkpoint.control","builtin.lsp.control","builtin.worktree.control"}.contains(source);
}
DecisionCandidate decisionCandidate(const ToolCall& call,std::string description){return {call.id,call.name,description,ii::json::serialize(call.arguments)};}
DecisionReport decide(const DecisionRequest& request,const ToolContext& context,const EventCallback& events){
    context.cancellation.throwIfCancelled();const auto& gate=*context.decisionGate;
    ii::json::Array candidates;for(const auto& c:request.candidates)candidates.push_back(ii::json::Object{{"id",std::string(c.id)},{"name",std::string(c.name)},{"description",std::string(c.description)},{"arguments",std::string(c.arguments)}});
    ii::json::Object immutable{{"stage",std::string(request.stage)},{"goal",std::string(request.goal)},{"candidates",candidates},
        {"required_modalities",int(request.requiredModalities)},
        {"min_success_probability",decimal(gate.options().minSuccessProbability)},{"min_expected_value",decimal(gate.options().minExpectedValue)}};
    ProcedureScope input("decision_input",context,immutable,events);
    DecisionInput supplied;try{supplied=gate.inputs(request);}catch(const std::exception& e){throw Error(ErrorCode::ConsumerFailure,std::string(e.what()));}
    auto output=input.returned(jsonInput(supplied),[owner=context.decisionGate,c=request.candidates](const ii::json::Object& o){try{owner->evaluate(c,parseInput(o));}catch(const std::exception& e){throw Error(ErrorCode::InvalidArgument,std::string(e.what()));}});
    context.cancellation.throwIfCancelled();ProcedureScope inference("decision",context,immutable,events);
    DecisionReport report;try{report=gate.evaluate(request.candidates,parseInput(output));}catch(const std::exception& e){throw Error(ErrorCode::InvalidArgument,std::string(e.what()));}
    auto result=toJson(report);result["stage"]=std::string(request.stage);inference.returned(result);return report;
}
}
}
