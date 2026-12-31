#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <iiJson/Document.h>
#include <string>
#include <set>
#include <cstdint>
#include <AgentText.h>
#include <RequestId.h>
#include <iiMultimodalAgent/agent/Notebook.h>

namespace iiMultimodalAgent::agent {
namespace {
constexpr std::ptrdiff_t maximumBytes=1024*1024;
void require(bool value,const std::string& message,ErrorCode code=ErrorCode::InvalidArgument) {
    if(!value)throw Error(code,message);
}
bool integer(const ii::json::Item& value) {
    return value.is_number()&&value.number()==value.integer()&&value.integer()>=0;
}
void source(const ii::json::Item& value) {
    if(value.is_text())return;
    require(value.is_array(),"Notebook cell source must be a string or string array");
    for(const auto& line:value.array())require(line.is_text(),"Notebook cell source contains a non-string line");
}
bool knownType(const std::string& value) {return value=="code"||value=="markdown"||value=="raw";}
ii::json::Object notebook(const std::string& bytes,const CancellationToken& token) {
    require(bytes.size()<=maximumBytes,"Notebook exceeds 1 MiB",ErrorCode::ResourceLimit);
    const std::string text=bytes;const bool decoderInvalid=!ii::core::valid_utf8(text);(void)(text);
    require(!decoderInvalid,"Notebook is not valid UTF-8");
    const auto document=ii::json::read_document(bytes).value_or(ii::json::Item{});
    require(document.is_object(),"Notebook is not a JSON object");
    const auto result=document.object();
    require(result["nbformat"].is_number()&&result["nbformat"].number()==4&&integer(result["nbformat_minor"]),"Only nbformat 4 notebooks are supported");
    require(result["metadata"].is_object()&&result["cells"].is_array(),"Notebook requires metadata and cells");
    const auto cells=result["cells"].array();require(cells.size()<=10000,"Notebook exceeds 10000 cells",ErrorCode::ResourceLimit);
    const bool idsRequired=result["nbformat_minor"].integer()>=5;
    static const agent_text::Pattern validId("\\A[A-Za-z0-9_-]{1,64}\\z");std::set<std::string> ids;
    for(const auto& value:cells) {
        token.throwIfCancelled();require(value.is_object(),"Notebook contains a non-object cell");const auto cell=value.object();
        require(cell["cell_type"].is_text()&&!cell["cell_type"].text().empty(),"Notebook cell type is missing");
        if(idsRequired||cell.contains("id")) {
            require(cell["id"].is_text()&&!cell["id"].text().empty(),"Notebook cell ID is missing or invalid");const auto id=cell["id"].text();
            require(!idsRequired||validId.search(id).matched(),"Notebook cell ID is invalid for nbformat 4.5");
            require(!ids.contains(id),"Notebook has duplicate cell IDs");ids.insert(id);
        }
        // Preserve unrecognized future cell types without interpreting or
        // normalizing their payload. Editing one explicitly is rejected below.
        if(!knownType(cell["cell_type"].text()))continue;
        require(cell["metadata"].is_object(),"Notebook cell metadata must be an object");source(cell["source"]);
        if(cell["cell_type"]=="code") {
            require(cell["outputs"].is_array(),"Code cell outputs must be an array");
            for(const auto& output:cell["outputs"].array())require(output.is_object(),"Code cell output must be an object");
            require(cell["execution_count"].null()||integer(cell["execution_count"]),"Code cell execution count must be null or a nonnegative integer");
        }else if(cell.contains("attachments"))require(cell["attachments"].is_object(),"Cell attachments must be an object");
    }
    return result;
}
}
void validateNotebookEditArguments(const ii::json::Object& args) {
    for(auto it=args.begin();it!=args.end();++it)require(std::set<std::string>{"notebook_path","new_source","cell_id","cell_type","edit_mode"}.contains(it->first),"Unknown notebook edit argument: "+it->first);
    require(args["notebook_path"].is_text()&&!args["notebook_path"].text().empty()&&!args["notebook_path"].text().contains('\0')
        &&args["notebook_path"].text().size()<=4096,"A notebook path is required");
    require(args["notebook_path"].text().ends_with(".ipynb"),"Notebook path must end in .ipynb");
    require(args["new_source"].is_text(),"new_source must be a string, including for delete");
    require(args["new_source"].text().size()<=maximumBytes,"Notebook source exceeds 1 MiB",ErrorCode::ResourceLimit);
    const auto mode=args["edit_mode"].text("replace");
    require(!args.contains("edit_mode")||(args["edit_mode"].is_text()&&std::set<std::string>{"replace","insert","delete"}.contains(mode)),"Invalid notebook edit mode");
    require(!args.contains("cell_type")||(args["cell_type"].is_text()&&std::set<std::string>{"code","markdown"}.contains(args["cell_type"].text())),"cell_type must be code or markdown");
    require(mode!="insert"||args.contains("cell_type"),"Inserting a cell requires cell_type");
    require(!args.contains("cell_id")||(args["cell_id"].is_text()&&!args["cell_id"].text().empty()&&args["cell_id"].text().size()<=1024),"Invalid cell_id");
    require(mode=="insert"||args.contains("cell_id"),"Replacing or deleting a cell requires cell_id");
}
NotebookEditResult editNotebook(const std::string& before,const ii::json::Object& args,const CancellationToken& token) {
    token.throwIfCancelled();validateNotebookEditArguments(args);auto value=notebook(before,token);auto cells=value["cells"].array();
    const auto mode=args["edit_mode"].text("replace"),selector=args["cell_id"].text();int index=0;
    if(args.contains("cell_id")) {
        index=-1;for(std::ptrdiff_t i=0;i<cells.size();++i)if(cells[i].object()["id"]==selector){index=int(i);break;}
        if(index<0) {
            static const agent_text::Pattern alias("\\Acell-([0-9]+)\\z");const auto match=alias.search(selector);bool ok=false;
            const auto number=match.matched()?agent_text::decimal<std::uint64_t>(match.group(1),&ok):0;
            require(ok&&number<std::uint64_t(cells.size()),"Notebook cell ID or index was not found");index=int(number);
        }
        if(mode=="insert")++index;
    }
    std::string id,type;
    if(mode=="insert") {
        require(cells.size()<10000,"Notebook exceeds 10000 cells",ErrorCode::ResourceLimit);
        type=args["cell_type"].text();ii::json::Object cell{{"cell_type",type},{"source",args["new_source"]},{"metadata",ii::json::Object{}}};
        if(value["nbformat_minor"].integer()>=5) {
            std::set<std::string> ids;for(const auto& item:cells)ids.insert(item.object()["id"].text());
            do{id=iiLocalLLM::detail::requestId();}while(ids.contains(id));cell["id"]=id;
        }
        if(type=="code"){cell["execution_count"]=nullptr;cell["outputs"]=ii::json::Array{};}
        cells.insert(cells.begin()+index,cell);
    }else {
        auto cell=cells[index].object();const auto originalType=cell["cell_type"].text();
        require(knownType(originalType),"Cannot edit an unsupported future notebook cell type");id=cell.field("id").text();
        type=mode=="delete"?originalType:args["cell_type"].text(originalType);
        if(mode=="delete")cells.erase(cells.begin()+(index));
        else {
            cell["source"]=args["new_source"];cell["cell_type"]=type;
            if(type=="code") {cell["outputs"]=ii::json::Array{};cell["execution_count"]=nullptr;cell.erase("attachments");}
            else {cell.erase("outputs");cell.erase("execution_count");}
            cells[index]=cell;
        }
    }
    if(id.empty())id="cell-"+std::to_string(index);
    value["cells"]=cells;token.throwIfCancelled();const auto content=ii::json::serialize(value);
    require(content.size()<=maximumBytes,"Edited notebook exceeds 1 MiB",ErrorCode::ResourceLimit);
    auto language=value["metadata"].object()["language_info"].object()["name"].text();if(language.empty())language="python";
    return {content,{{"cell_id",id},{"cell_index",index},{"cell_type",type},{"new_source",args["new_source"]},{"language",language},
        {"edit_mode",mode},{"cell_count",cells.size()},{"nbformat",4},{"nbformat_minor",value["nbformat_minor"]}}};
}
}
