#include <iiSDKCore/Runtime/Callbacks.h>
#include <thread>
#include <iiJson/Document.h>
#include <string>
#include <string_view>
#include <memory>
#include "NativeQuestionBridge.h"

#include <stdexcept>

namespace iiMultimodalAgent::agent::presentation {
namespace {
QuestionRequest fromRecord(const ii::json::Object& row) {
    QuestionRequest result;
    result.id = row.field("request_id").text();
    const auto request = row.field("request").object();
    const auto input = request.field("input").object();
    for (const auto& item : input.field("questions").array()) {
        const auto source = item.object();
        Question question;
        question.text = source.field("question").text();
        question.header = source.field("header").text();
        question.multiple = source.field("multiSelect").flag();
        for (const auto& value : source.field("options").array()) {
            const auto option = value.object();
            question.options.push_back({option.field("label").text(),
                option.field("description").text(), option.field("preview").text()});
        }
        result.questions.push_back(std::move(question));
    }
    return result;
}
}

NativeQuestionBridge::NativeQuestionBridge(QuestionInbox* inbox, std::shared_ptr<NativeQuestionViewModel> model)
    : callbacks(inbox ? inbox->callbacks.events : throw std::invalid_argument("Missing question inbox")), inbox_(inbox), model_(model) {
    if (!model || inbox->owner != std::this_thread::get_id())
        throw std::invalid_argument("The question bridge requires an inbox and model on its owner thread");
    const ii::runtime::Observed<NativeQuestionBridge> self(this);
    model->setActions([self](const QuestionResponse& response) { return self && self->submit(response); },
                      [self](std::string_view id) { return self && self->reject(id); });
    inbox->requestDelta.subscribe(callbacks, [this](const std::string& id) { changed(id); });
    inbox->requestsReconciled.subscribe(callbacks, [this] { (void)reconcile(); });
    inbox->errorChanged.subscribe(callbacks, [this] { errorChanged(); });
    const auto weak = model_;
    inbox->retired.subscribe(callbacks, [weak] {
        if (auto target = weak.lock()) (void)target->update.send({{}, ""});
    });
    if (!reconcile()) throw std::invalid_argument("Could not reconcile the initial question inbox");
}

bool NativeQuestionBridge::reconcile() {
    auto model = model_.lock();
    if (!model || !inbox_) return false;
    QuestionUpdate value;
    for (const auto& item : inbox_->requests()) value.requests.push_back(fromRecord(item.object()));
    value.error = inbox_->errorString();
    return model->update.send(value).has_value();
}
void NativeQuestionBridge::changed(const std::string& id) {
    auto model = model_.lock();
    if (!model || !inbox_) return;
    const auto item = inbox_->requestSnapshot(id);
    QuestionDelta value{.id = id};
    if (item.position >= 0) {
        value.value = fromRecord(item.request);
        value.index = static_cast<std::size_t>(item.position);
    }
    // A gap, stale index or inconsistent payload requires one explicit
    // reconciliation; unchanged notifications do not trigger a full refresh.
    if (!model->change.send(value)) (void)reconcile();
}
void NativeQuestionBridge::errorChanged() {
    auto model = model_.lock();
    if (model && inbox_) (void)model->setError.send({inbox_->errorString()});
}
bool NativeQuestionBridge::submit(const QuestionResponse& response) {
    const auto inbox = inbox_;
    if (!inbox) return false;
    ii::json::Object answers, annotations;
    for (const auto& [key, value] : response.answers) answers.set(std::string(key), std::string(value));
    for (const auto& [key, value] : response.annotations) {
        ii::json::Object annotation;
        if (!value.preview.empty()) annotation.set("preview", std::string(value.preview));
        if (!value.notes.empty()) annotation.set("notes", std::string(value.notes));
        annotations.set(std::string(key), annotation);
    }
    return inbox->submit(std::string(response.id), answers, annotations);
}
bool NativeQuestionBridge::reject(std::string_view id) {
    const auto inbox = inbox_;
    return inbox && inbox->reject(std::string(id));
}
} // namespace iiMultimodalAgent::agent::presentation
