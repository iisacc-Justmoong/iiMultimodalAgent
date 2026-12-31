#pragma once
#include <iiSDKCore/Runtime/Callbacks.h>



#include <string>
#include <string_view>


#include <iiMultimodalAgent/agent/NativeQuestionViewModel.h>
#include <iiMultimodalAgent/agent/QuestionInbox.h>
#include <memory>

namespace iiMultimodalAgent::agent::presentation {
// Owner-thread event adapter; no view, LVUI, or iiGUI dependency. It borrows
// the inbox and model and observes their existing owner-thread events.
class IIMULTIMODALAGENT_EXPORT NativeQuestionBridge final {
public:
    ii::runtime::CallbackScope callbacks;
    NativeQuestionBridge(QuestionInbox* inbox, std::shared_ptr<NativeQuestionViewModel> model);
    // Explicit full recovery after reconnect or suspected missed notifications.
    [[nodiscard]] bool reconcile();
private:
    void changed(const std::string& id);
    void errorChanged();
    bool submit(const QuestionResponse& result);
    bool reject(std::string_view id);
    ii::runtime::Observed<QuestionInbox> inbox_;
    std::weak_ptr<NativeQuestionViewModel> model_;
};
} // namespace iiMultimodalAgent::agent::presentation
