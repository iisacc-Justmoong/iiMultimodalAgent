#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

#include <iiMultimodalAgent/agent/Types.h>

namespace iiMultimodalAgent::agent {
enum class ProcedureAction { Continue, Replace, Cancel };
struct ProcedureResponse {
    ProcedureAction action = ProcedureAction::Continue;
    ii::json::Object output;
    std::string reason;
};
struct ProcedureOptions {
    std::vector<std::string> intercept; // Host-selected return boundaries; empty observes without waiting.
    int timeoutMs = 120000;
    int maxRecords = 1024;
    int maxRecordBytes = 8 * 1024 * 1024;
    int maxBytes = 32 * 1024 * 1024;
};
using ProcedureCallback = std::function<ProcedureResponse(const ii::json::Object&,const CancellationToken&)>;
// A host-owned, bounded return channel. Records are transient, not authority or
// a durable work queue. One API client owns one channel, including its children.
class IIMULTIMODALAGENT_EXPORT Procedures final {
    struct Impl;
public:
    using Validator = std::function<void(const ii::json::Object&)>;
    explicit Procedures(ProcedureOptions = {}, ProcedureCallback = {});
    ~Procedures();
    Procedures(const Procedures&) = delete;
    Procedures& operator=(const Procedures&) = delete;
    ii::json::Object list(const std::string& ownerSessionId, std::int64_t after = 0, int limit = 128) const;
    ii::json::Object respond(const std::string& procedureId,const ii::json::Object& response,const std::string& ownerSessionId = {});
    void close();
private:
    friend class ProcedureScope;
    ii::json::Object begin(const std::string&,const ToolContext&,const ii::json::Object&);
    ii::json::Object finish(const std::string&,const ii::json::Object&,Validator,const CancellationToken&,const EventCallback&);
    void fail(const std::string&,const std::string&,bool,const EventCallback&,ErrorCode) noexcept;
    std::shared_ptr<Impl> d;
};
// A lexical procedure. Unwinding always closes its record; callbacks must not
// synchronously wait for, destroy or re-enter the owning Engine's session.
class IIMULTIMODALAGENT_EXPORT ProcedureScope final {
public:
    ProcedureScope(std::string kind,const ToolContext&,ii::json::Object input = {},EventCallback = {});
    ~ProcedureScope();
    ProcedureScope(const ProcedureScope&) = delete;
    ProcedureScope& operator=(const ProcedureScope&) = delete;
    std::string id() const {return id_;}
    ii::json::Object returned(ii::json::Object,Procedures::Validator = {});
    void fail(std::string reason,bool cancelled = false,ErrorCode = ErrorCode::RuntimeFailure) noexcept;
private:
    std::shared_ptr<Procedures> channel_;
    std::string id_;
    CancellationToken token_;
    EventCallback events_;
    bool ended_ = false;
};
}
