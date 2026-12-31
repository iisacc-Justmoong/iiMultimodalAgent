#pragma once
#include <iiJson/Document.h>
#include <string>

#include <iiMultimodalAgent/agent/Lsp.h>
namespace iiMultimodalAgent::agent::detail {
class LanguageServer {
public:
    LanguageServer(LspServerOptions,LspOptions,std::string root);
    ~LanguageServer();
    ii::json::Item query(std::string operation,std::string file,std::string language,std::string text,int line,int character,std::string query,const CancellationToken&);
    ii::json::Object snapshot() const;
    void close();
private:
    class Impl;
    std::unique_ptr<Impl> d;
};
}
