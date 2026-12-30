# iisdk:consumer-application
cmake_minimum_required(VERSION 3.24)
project(HarnessHostTests LANGUAGES CXX)
include(CTest)
# The application composes three installed interfaces. No sibling SDK leaks into the harness package.
find_package(iiSDKCore CONFIG REQUIRED COMPONENTS Runtime)
find_package(iiComputerUse CONFIG REQUIRED)
find_package(iiAgentApplicationInterface CONFIG REQUIRED)
find_package(iiMultimodalAgent 0.1.3 CONFIG REQUIRED)
add_executable(HarnessHostTests src/HostTests.cpp src/Bindings.cpp)
target_link_libraries(HarnessHostTests PRIVATE iiComputerUse::iiComputerUse
    iiAgentApplicationInterface::iiAgentApplicationInterface iiMultimodalAgent::iiMultimodalAgent)
target_compile_features(HarnessHostTests PRIVATE cxx_std_23)
add_test(NAME harness.installed.host COMMAND HarnessHostTests)
set_tests_properties(harness.installed.host PROPERTIES TIMEOUT 60)
install(TARGETS HarnessHostTests RUNTIME DESTINATION bin)
