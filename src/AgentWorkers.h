#pragma once
#include <iiSDKCore/Runtime/Runtime.h>
#include <iiMultimodalAgent/Inference.h>
#include <optional>
#include <stdexcept>

namespace iiMultimodalAgent::work {
using Workers = std::optional<ii::runtime::Runtime>;
/// Admission is already bounded by each protocol. A slot remains occupied until
/// its callback returns, including callbacks publishing their final message.
/// Keep one extra slot per active worker for reentrant follow-up requests.
inline ii::runtime::RuntimeOptions limits(int active,std::size_t queued=0) {
    if(active<1 || active>256 || queued>1000000)
        throw Error(ErrorCode::InvalidArgument,"Invalid worker or queue limit");
    return {.workers=std::size_t(active),.capacity=2*std::size_t(active)+queued,.queues=1};
}
/// Admission errors stay synchronous. The owner holds the run table lock
/// through submission so cancellation cannot observe an unregistered token.
inline ii::runtime::TaskToken submit(ii::runtime::Runtime& owner, ii::runtime::Task task) {
    auto accepted=owner.post(std::move(task));
    if(!accepted)throw Error(ErrorCode::QueueFull,"Worker queue cannot accept another task");
    return accepted.token;
}
/// Always join outside the protocol state lock, after rejecting new requests.
inline void finish(ii::runtime::Runtime& owner) {
    if(!owner.join())throw Error(ErrorCode::RuntimeFailure,"Could not join native workers");
}
}
