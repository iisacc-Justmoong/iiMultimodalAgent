#include "SignalRecorder.h"
#include <string>

struct CustomPayload{int number;std::string text;};
int main() {
    agent_ctest::CTestRunner runner;
    runner.run("recordsArgumentsAndWaits",[]{
        ii::runtime::EventLoop loop(16);
        ii::runtime::CallbackScope sender(loop);
        ii::runtime::Event<std::string,bool> event;
        agent_ctest::SignalRecorder records(loop,event);
        event.publish("first",true);
        CTEST_COMPARE(records.size(),1);
        CTEST_COMPARE(std::get<0>(records[0]),std::string("first"));
        CTEST_CHECK(std::get<1>(records[0]));
        CTEST_CHECK(bool(sender.defer([&]{event.publish("second",false);})));
        CTEST_CHECK(records.wait(1000));
        CTEST_COMPARE(records.size(),2);
        CTEST_COMPARE(std::get<0>(records.back()),std::string("second"));
        CTEST_CHECK(!std::get<1>(records[1]));
        CTEST_CHECK(!records.wait(0));
    });
    runner.run("preservesCustomPayload",[]{
        ii::runtime::EventLoop loop(16);
        ii::runtime::Event<CustomPayload> event;
        agent_ctest::SignalRecorder records(loop,event);
        event.publish({42,"payload"});
        CTEST_COMPARE(records.size(),1);
        auto payload=std::get<0>(records[0]);
        CTEST_COMPARE(payload.number,42);CTEST_COMPARE(payload.text,std::string("payload"));
    });
    runner.run("disconnectsWhenRecorderIsDestroyed",[]{
        ii::runtime::EventLoop loop(16);
        ii::runtime::Event<> event;
        {agent_ctest::SignalRecorder records(loop,event);event.publish();CTEST_COMPARE(records.size(),1);}
        CTEST_COMPARE(event.publish(),std::size_t(0));
    });
    runner.run("retiresDeferredWorkDuringFailure",[]{
        ii::runtime::EventLoop loop(16);bool invoked=false;
        try{
            ii::runtime::CallbackScope owner(loop);
            CTEST_CHECK(bool(owner.defer([&]{invoked=true;})));
            throw std::runtime_error("test exception");
        } catch(const std::runtime_error&) {}
        (void)loop.poll();CTEST_CHECK(!invoked);
    });
    // The constructor requires an event reference. A missing sender is now
    // rejected by the type system before a subscription can be attempted.
    static_assert(!std::is_constructible_v<agent_ctest::SignalRecorder<>,ii::runtime::EventLoop&,std::nullptr_t>);
    return runner.result();
}
