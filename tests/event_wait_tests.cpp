#include "EventWait.h"
int main() {
    agent_ctest::CTestRunner runner;
    runner.run("waitsForTimer",[]{
        ii::runtime::EventLoop events(16);
        ii::runtime::Alarm timer(events);
        bool ready=false;
        timer.elapsed=[&]{ready=true;};
        timer.once(std::chrono::milliseconds(1));
        INBOX_WAIT_VERIFY(ready,1000);
    });
    runner.run("reportsTimeout",[]{CTEST_CHECK(!agent_ctest::waitFor([]{return false;},0));});
    runner.run("processesEventsForTheRequestedDuration",[]{
        ii::runtime::EventLoop events(16);
        bool delivered=false;
        ii::runtime::CallbackScope owner(events);
        CTEST_CHECK(bool(owner.defer([&]{delivered=true;})));
        auto start=std::chrono::steady_clock::now();
        while(std::chrono::steady_clock::now()-start<std::chrono::milliseconds(15)){
            (void)events.poll();
            agent_ctest::processFor(1);
        }
        CTEST_CHECK(delivered);
        CTEST_CHECK(std::chrono::steady_clock::now()-start>=std::chrono::milliseconds(15));
    });
    return runner.result();
}
