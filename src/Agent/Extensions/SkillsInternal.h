#pragma once
#include <string>
#include <vector>

#include <iiMultimodalAgent/agent/Skills.h>
#include <iiMultimodalAgent/agent/Tools.h>
namespace iiMultimodalAgent::agent::detail {
Tool skillTool(const std::string& workingDirectory, const SkillOptions&, const SkillForkExecutor& = {}, const SkillForkRequest& = {});
SkillCatalog executableSkills(const std::string& workingDirectory, const SkillOptions&, bool canFork, const CancellationToken& = {});
// Recover committed native Skill results; never rerun file reads or tools.
std::vector<Message> pendingSkillMessages(const std::vector<Message>&);
std::vector<std::string> skillAllowedTools(const Message&); // Validated metadata of a freshly loaded native snapshot only.
}
