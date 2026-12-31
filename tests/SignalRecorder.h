#pragma once
#include "EventWait.h"
#include <tuple>
#include <vector>

namespace agent_ctest {
/// Retain typed values for assertions. Destroying the callback scope retires
/// all subscriptions before any captured row can become inaccessible.
template<class... Fields> class SignalRecorder final {
    using Row=std::tuple<Fields...>;
    std::vector<Row> rows_;
    ii::runtime::CallbackScope receiver_;
public:
    SignalRecorder(ii::runtime::EventLoop& events,ii::runtime::Event<Fields...>& event):receiver_(events) {
        event.subscribe(receiver_,[this](const Fields&... values){rows_.emplace_back(values...);});
    }
    int size() const{return static_cast<int>(rows_.size());}
    int count() const{return size();}
    bool empty() const{return rows_.empty();}
    const Row& operator[](std::size_t n) const{return rows_.at(n);}
    const Row& back() const{return rows_.back();}
    auto begin() const{return rows_.cbegin();}
    auto end() const{return rows_.cend();}
    bool wait(int timeoutMs=5000) {
        const auto before=size();
        return agent_ctest::waitFor(receiver_.events,[&]{return size()>before;},timeoutMs);
    }
};
}
