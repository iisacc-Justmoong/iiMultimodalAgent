#pragma once
#include "CTestSupport.h"
#include <iiSDKCore/Runtime/Callbacks.h>
#include <chrono>
#include <thread>

namespace agent_ctest {
inline void processFor(int ms) {std::this_thread::sleep_for(std::chrono::milliseconds(ms));}
template<class Predicate> bool waitFor(Predicate&& predicate,int timeoutMs) {
    auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeoutMs);
    while(!predicate()){
        if(std::chrono::steady_clock::now()>=deadline)return false;
        processFor(2);
    }
    return true;
}
/// Only the test owning the event loop may pump it. Never keep an implicit
/// application loop, which could deliver callbacks to another test case.
template<class Predicate> bool waitFor(ii::runtime::EventLoop& loop,Predicate&& predicate,int timeoutMs) {
    return waitFor([&]{(void)loop.poll();return predicate();},timeoutMs);
}
}
#define INBOX_WAIT_VERIFY(expression, limit) CTEST_CHECK(::agent_ctest::waitFor(events,[&]{return bool(expression);},limit))
#define INBOX_WAIT_DEFAULT(expression) INBOX_WAIT_VERIFY(expression,5000)
#define INBOX_WAIT_COMPARE(actual,expected) INBOX_WAIT_DEFAULT((actual)==(expected))

#define CTEST_WAIT_VERIFY(expression, timeout_ms) \
    do { \
        if (!::agent_ctest::waitFor([&] { return bool(expression); }, (timeout_ms))) \
            ::agent_ctest::fail(__FILE__, __LINE__, "timed out waiting for " #expression); \
    } while (false)

#define CTEST_WAIT_DEFAULT(expression) CTEST_WAIT_VERIFY(expression, 5000)

#define CTEST_WAIT_COMPARE_TIMEOUT(actual, expected, timeout_ms) \
    CTEST_WAIT_VERIFY(((actual) == (expected)), (timeout_ms))
#define CTEST_WAIT_COMPARE(actual, expected) CTEST_WAIT_COMPARE_TIMEOUT(actual, expected, 5000)
