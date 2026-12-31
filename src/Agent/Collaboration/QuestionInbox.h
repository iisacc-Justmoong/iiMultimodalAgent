#pragma once
#include <iiSDKCore/Runtime/Callbacks.h>
#include <thread>


#include <iiJson/Document.h>
#include <string>
#include <memory>

#include <iiMultimodalAgent/agent/PermissionRequests.h>

namespace iiMultimodalAgent::agent {
struct QuestionInboxSnapshot final {
    int position = -1;
    ii::json::Object request;
};
// GUI-thread adapter for native AskUserQuestion. Hooks block only their worker;
// the UI reads stable snapshots and submits answers on this object's thread.
class IIMULTIMODALAGENT_EXPORT QuestionInbox final {
public:
    // All UI access is confined to the host's dispatch thread.
    ii::runtime::CallbackScope callbacks;
    const std::thread::id owner=std::this_thread::get_id();
    explicit QuestionInbox(ii::runtime::EventLoop& events, PermissionRequestsOptions = {});
    explicit QuestionInbox(ii::runtime::EventLoop& events, std::shared_ptr<PermissionRequests>);
    ~QuestionInbox();
    Hook hook() const; // Only handles native AskUserQuestion permission requests.
    ii::json::Array requests() const;
    [[nodiscard]] QuestionInboxSnapshot requestSnapshot(const std::string& requestId) const;
    std::string errorString() const;
    void refresh();
    bool submit(const std::string& requestId,const ii::json::Object& answers,const ii::json::Object& annotations = {});
    bool reject(const std::string& requestId,const std::string& reason = {});
    void close();
    ii::runtime::Event<> retired;
    ii::runtime::Event<> requestsChanged;
    // A consumer can query only this request; position -1 means it was removed.
    ii::runtime::Event<std::string> requestDelta;
    // Explicit refresh is also a recovery boundary even when the source was unchanged.
    ii::runtime::Event<> requestsReconciled;
    ii::runtime::Event<> errorChanged;
private:
    QuestionInbox(ii::runtime::EventLoop&,std::shared_ptr<PermissionRequests>,bool owned);
    bool finish(const std::string&,const ii::json::Object&,const ii::json::Object&,const std::optional<std::string>&);
    void requestChanged(const std::string& requestId);
    void error(std::string);
    class Impl;
    std::unique_ptr<Impl> d;
};
}
