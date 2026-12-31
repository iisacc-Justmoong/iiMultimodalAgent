#pragma once
#include <algorithm>

#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <set>

#include <iiMultimodalAgent/agent/Tools.h>

namespace iiMultimodalAgent::agent::detail {
// Shared validation for trusted C++ responses and decoded command output. This
// validates the reference wire shape, not the host's ability to persist it.
inline void validatePermissionUpdates(const ii::json::Array& updates) {
    auto require=[](bool value){if(!value)throw Error(ErrorCode::InvalidArgument,"Invalid permission update");};
    require(updates.size()<=256&&ii::json::serialize(updates).size()<=65536);
    auto string=[&](const ii::json::Item& value,int limit=4096){require(value.is_text()&&!value.text().empty()
        &&!value.text().contains('\0')&&value.text().size()<=limit);};
    auto keys=[&](const ii::json::Object& object,const std::vector<std::string>& names){for(auto i=object.begin();i!=object.end();++i)require(std::ranges::contains(names,i->first));};
    for(const auto& value:updates) {
        require(value.is_object());const auto update=value.object();
        require(std::set<std::string>{"userSettings","projectSettings","localSettings","session","cliArg"}.contains(update["destination"].text()));
        const auto type=update["type"].text();
        if(std::set<std::string>{"addRules","replaceRules","removeRules"}.contains(type)) {
            keys(update,{"type","destination","behavior","rules"});require(std::set<std::string>{"allow","deny","ask"}.contains(update["behavior"].text()));
            require(update["rules"].is_array()&&update["rules"].array().size()<=256);
            for(const auto& item:update["rules"].array()) {
                require(item.is_object());const auto rule=item.object();keys(rule,{"toolName","ruleContent"});string(rule["toolName"],512);
                if(rule.contains("ruleContent")) {require(rule["ruleContent"].is_text());const auto content=rule["ruleContent"].text();require(content.size()<=4096&&!content.contains('\0'));}
            }
        } else if(type=="setMode") {
            keys(update,{"type","destination","mode"});require(std::set<std::string>{"default","acceptEdits","bypassPermissions","plan","dontAsk"}.contains(update["mode"].text()));
        } else if(type=="addDirectories"||type=="removeDirectories") {
            keys(update,{"type","destination","directories"});require(update["directories"].is_array()&&update["directories"].array().size()<=128);
            for(const auto& directory:update["directories"].array())string(directory);
        } else require(false);
    }
}
inline void validatePermissionResponse(const PermissionResponse& response) {
    if((response.behavior!=PermissionBehavior::Allow&&response.behavior!=PermissionBehavior::Deny)
        ||(response.behavior==PermissionBehavior::Allow&&response.interrupt)
        ||(response.behavior==PermissionBehavior::Deny&&(response.updatedArguments||!response.updatedPermissions.empty()))
        ||response.message.size()>65536||response.message.contains('\0')
        ||(response.updatedArguments&&ii::json::serialize(*response.updatedArguments).size()>4*1024*1024))
        throw Error(ErrorCode::InvalidArgument,"Invalid permission response");
    validatePermissionUpdates(response.updatedPermissions);
}
}
