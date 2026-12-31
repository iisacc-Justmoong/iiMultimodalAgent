#include <iostream>
#include <iiSDKCore/Core/Text/Arguments.h>
#include <iiSDKCore/Core/Text/Number.h>
#include <thread>
#include <format>
#include <set>
#include <AgentText.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <iiMultimodalAgent/agent/Rag.h>

namespace a = iiMultimodalAgent::agent;
namespace {
void output(const ii::json::Object& object) {
    std::cout<<ii::json::serialize(object)<<'\n';
}
}

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv,argv+argc);
    try {
        if (args.size() == 2 && args[1] == "--version") {
            std::cout << "iimagent-rag " << IILOCALLLM_APP_VERSION << '\n';
            return 0;
        }
        if (args.size() < 4 || args.size() > 5) {
            std::cerr << "Usage: iimagent-rag put STORE SOURCE_JSON | remove STORE SOURCE_ID | search STORE QUERY [LIMIT]\n";
            return 2;
        }
        const auto operation = args[1];
        a::KnowledgeIndex index(args[2]);
        if (operation == "put" && args.size() == 4) {
            const auto bytes=iiFileProvider::native::File::read(iiFileProvider::fsio::path(args[3]),2*1024*1024);
            const auto document = ii::json::read_document(bytes).value_or(ii::json::Item{});
            if (!document.is_object())
                throw std::runtime_error("Invalid source JSON");
            const auto source = a::knowledgeSourceFromJson(document.object());
            index.upsert(source);
            output({{"source_id", source.id}, {"revision", source.revision}, {"updated", true}});
        } else if (operation == "remove" && args.size() == 4) {
            output({{"source_id", args[3]}, {"removed", index.remove(args[3])}});
        } else if (operation == "search") {
            bool ok = true;
            const int limit = args.size() == 5 ? agent_text::decimal<int>(args[4],&ok) : 6;
            if (!ok) throw std::runtime_error("Limit must be an integer");
            ii::json::Array hits;
            for (const auto& hit : index.search(args[3], limit)) hits.push_back(a::toJson(hit));
            output({{"hits", hits}, {"ranking", "lexical"}, {"evidence_is_untrusted", true}});
        } else {
            throw std::runtime_error("Invalid operation or arguments");
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
