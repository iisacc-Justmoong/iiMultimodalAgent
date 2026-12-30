# All runtime, process and plugin code belongs to the existing agent shared library.
option(IIMULTIMODALAGENT_NATIVE_DESKTOP "Probe and control host-selected desktop applications" ON)
option(IIMULTIMODALAGENT_ATSPI "Use optional system GIO for Linux AT-SPI" ON)
option(IIMULTIMODALAGENT_BUILD_PYTHON "Build native Python agent bindings" OFF)
option(IIMULTIMODALAGENT_BUILD_EXAMPLE "Build the in-memory conversation example" OFF)
target_sources(iiMultimodalAgent PRIVATE
    src/Agent/Runtime/RuntimeMount.cpp
    src/Agent/Harness/MountedTools.cpp
    src/Agent/Harness/Harness.cpp
    src/Agent/Harness/Dispatch.cpp
    src/Agent/Harness/Desktop.cpp
    src/Agent/Harness/CorePlugin.cpp)
add_library(iiAgentHarness::iiAgentHarness ALIAS iiMultimodalAgent)
set(_mount_dir src/Agent/Harness)
set(_native_surface 0)
if(IIMULTIMODALAGENT_ATSPI AND (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
        (BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND NOT CMAKE_CROSSCOMPILING)))
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(AgentGio QUIET IMPORTED_TARGET gio-2.0)
    endif()
endif()
if(IIMULTIMODALAGENT_NATIVE_DESKTOP)
    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        target_sources(iiMultimodalAgent PRIVATE ${_mount_dir}/MacDesktop.cpp)
        target_compile_definitions(iiMultimodalAgent PRIVATE IIAH_MAC)
        target_link_libraries(iiMultimodalAgent PRIVATE "-framework ApplicationServices" "-framework CoreFoundation")
        set(_native_surface 1)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
        target_sources(iiMultimodalAgent PRIVATE ${_mount_dir}/WindowsDesktop.cpp)
        target_compile_definitions(iiMultimodalAgent PRIVATE IIAH_WINDOWS)
        target_link_libraries(iiMultimodalAgent PRIVATE user32 ole32 oleaut32 uuid)
        set(_native_surface 1)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(iiMultimodalAgent PRIVATE IIAH_LINUX)
        if(TARGET PkgConfig::AgentGio)
            target_sources(iiMultimodalAgent PRIVATE ${_mount_dir}/LinuxDesktop.cpp)
            target_compile_definitions(iiMultimodalAgent PRIVATE IIAH_ATSPI)
            target_link_libraries(iiMultimodalAgent PRIVATE PkgConfig::AgentGio)
            set(_native_surface 1)
        endif()
    endif()
endif()
target_compile_definitions(iiMultimodalAgent PUBLIC
    IIMULTIMODALAGENT_NATIVE_SURFACE=${_native_surface} IIAGENTHARNESS_NATIVE_SURFACE=${_native_surface}
    IISDK_IMPORT_IIAGENTHARNESS_ALL=1)
install(FILES ${_mount_dir}/Harness.h ${_mount_dir}/Desktop.h ${_mount_dir}/CorePlugin.h
    ${_mount_dir}/Extensions.h src/Agent/Runtime/RuntimeMount.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/iiMultimodalAgent/agent)
install(FILES src/ModuleImports/iiAgentHarness DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/iisdk)
# Older clients also include these paths directly. Forward to the installed agent
# headers so a translation unit can mix the old and new spellings without redefining types.
foreach(_name IN ITEMS Harness Desktop CorePlugin Extensions)
    set(_forward "${CMAKE_CURRENT_BINARY_DIR}/include/iiAgentHarness/${_name}.h")
    file(GENERATE OUTPUT "${_forward}" CONTENT
        "#pragma once\n#include <iiMultimodalAgent/agent/${_name}.h>\n")
    install(FILES "${_forward}" DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/iiAgentHarness)
endforeach()
install(FILES resources/agent/licenses/iiAgentHarness-LICENSE
    DESTINATION ${CMAKE_INSTALL_DATADIR}/iiMultimodalAgent/licenses)
# Compatibility is a forwarding config only. Do not install another library or export set.
configure_package_config_file(cmake/iiAgentHarnessConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/iiAgentHarnessConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/iiAgentHarness)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/iiAgentHarnessConfigVersion.cmake
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/iiAgentHarnessConfig.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/iiAgentHarnessConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/iiAgentHarness)
if(IIMULTIMODALAGENT_BUILD_EXAMPLE)
    add_executable(AgentConversation example/conversation.cpp)
    target_link_libraries(AgentConversation PRIVATE iiMultimodalAgent)
endif()
if(IIMULTIMODALAGENT_BUILD_PYTHON)
    find_package(Python3 REQUIRED COMPONENTS Interpreter Development.Module)
    find_package(pybind11 3 CONFIG REQUIRED HINTS
        "${CMAKE_CURRENT_SOURCE_DIR}/../resources/dependencies/pybind11-3.1.0/pybind11/share/cmake/pybind11")
    pybind11_add_module(AgentPython MODULE NO_EXTRAS src/python/AgentBindings.cpp src/python/SessionBridge.cpp)
    set_target_properties(AgentPython PROPERTIES OUTPUT_NAME iiMultimodalAgent
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/python")
    target_link_libraries(AgentPython PRIVATE iiMultimodalAgent)
    if(APPLE)
        set_target_properties(AgentPython PROPERTIES INSTALL_RPATH "@loader_path/../.." INSTALL_RPATH_USE_LINK_PATH YES)
    elseif(UNIX)
        set_target_properties(AgentPython PROPERTIES INSTALL_RPATH "$ORIGIN/../.." INSTALL_RPATH_USE_LINK_PATH YES)
    endif()
    set(_agent_python_dir ${CMAKE_INSTALL_LIBDIR}/iiMultimodalAgent/python)
    install(TARGETS AgentPython LIBRARY DESTINATION ${_agent_python_dir} RUNTIME DESTINATION ${_agent_python_dir})
    configure_file(src/python/iiAgentHarness.py python/iiAgentHarness.py COPYONLY)
    install(FILES src/python/iiAgentHarness.py DESTINATION ${_agent_python_dir})
    install(FILES resources/agent/licenses/pybind11-LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/iiMultimodalAgent/licenses)
endif()
if(BUILD_TESTING)
    include(tests/harness/Tests.cmake)
endif()
