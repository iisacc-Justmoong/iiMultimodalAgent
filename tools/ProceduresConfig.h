#pragma once


#include <PathInfo.h>

#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <map>

#include "PrivateFile.h"
#include <iiMultimodalAgent/agent/Procedures.h>
#include <cmath>
namespace iiLocalLLMClient {
inline iiMultimodalAgent::agent::ProcedureOptions proceduresConfig(const std::string& path,const std::string& workspace){
    using namespace iiLocalLLM; using namespace iiMultimodalAgent;agent::ProcedureOptions options;if(path.empty())return options;
    const auto canonical=iiFileProvider::fsio::PathInfo(path).canonical();
    if(canonical.empty()||canonical==workspace||canonical.starts_with(workspace.ends_with('/')?workspace:workspace+'/'))throw Error(ErrorCode::InvalidArgument,"Procedure host configuration must be outside the workspace");
    const auto document=ii::json::read_document(readPrivateFile(path,128*1024)).value_or(ii::json::Item{});
    if(!document.is_object())throw Error(ErrorCode::InvalidArgument,"Procedure configuration must be a JSON object");
    const std::map<std::string,int*> numbers{{"timeout_ms",&options.timeoutMs},{"max_records",&options.maxRecords},{"max_record_bytes",&options.maxRecordBytes},{"max_bytes",&options.maxBytes}};
    const auto object=document.object();for(auto it=object.begin();it!=object.end();++it){
        if(it->first=="intercept"){
            if(!it->second.is_array())throw Error(ErrorCode::InvalidArgument,"Procedure intercept must be an array");
            for(const auto& value:it->second.array()){if(!value.is_text())throw Error(ErrorCode::InvalidArgument,"Procedure intercept kinds must be strings");options.intercept.push_back(value.text());}
        }else{
            if(!numbers.contains(it->first)||!it->second.is_number()||it->second.number()<1||it->second.number()>268435456||std::floor(it->second.number())!=it->second.number())throw Error(ErrorCode::InvalidArgument,"Invalid procedure configuration field: "+it->first);
            *numbers.at(it->first)=it->second.int32();
        }
    }
    agent::Procedures validate(options);return options;
}
}
