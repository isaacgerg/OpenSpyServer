cmake_minimum_required(VERSION 3.16)
# The one place the version is written. The last number goes up by one with every push to GitHub.
project(OpenSpyServer VERSION 0.2.12 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()
option(OSS_BUILD_SERVER "Build the server and the command-line client" ON)
option(OSS_BUILD_TESTS "Build the tests" ON)
option(OSS_SANITIZE "Build with the address and undefined-behaviour sanitisers" OFF)

add_library(oss_warnings INTERFACE)
if(MSVC)
    target_compile_definitions(oss_warnings INTERFACE _CRT_SECURE_NO_WARNINGS _USE_MATH_DEFINES NOMINMAX)
    target_compile_options(oss_warnings INTERFACE /utf-8 /W4 /wd4100 /wd4244 /wd4267)
else()
    target_compile_options(oss_warnings INTERFACE -Wall -Wextra)
    if(OSS_SANITIZE)
        target_compile_options(oss_warnings INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(oss_warnings INTERFACE -fsanitize=address,undefined)
    endif()
endif()

# The part a client needs: the message format and the sample coder. No dependencies.
add_library(oss STATIC src/codec.cpp src/arith.cpp src/protocol.cpp)
target_include_directories(oss PUBLIC include)
target_link_libraries(oss PRIVATE oss_warnings)
set_target_properties(oss PROPERTIES POSITION_INDEPENDENT_CODE ON)

# The zstd and xz wrappers of Iq blocks, from the system's libraries. Only this library links them.
find_package(PkgConfig QUIET)
add_library(oss_packing STATIC src/packing.cpp)
target_link_libraries(oss_packing PUBLIC oss PRIVATE oss_warnings)
set(_oss_wrappers "")
# OSS_WITH_<name>: AUTO takes the library if pkg-config finds it, ON stops without it, OFF leaves it out
function(oss_wrapper name prefix module)
    set(OSS_WITH_${name} AUTO CACHE STRING "Wrap Iq blocks with ${module}: AUTO, ON or OFF")
    set_property(CACHE OSS_WITH_${name} PROPERTY STRINGS AUTO ON OFF)
    string(TOUPPER "${OSS_WITH_${name}}" want)
    if(NOT want MATCHES "^(AUTO|ON|OFF)$")
        message(FATAL_ERROR "OSS_WITH_${name} is ${OSS_WITH_${name}}: it has to be AUTO, ON or OFF")
    endif()
    if(want STREQUAL "OFF")
        return()
    endif()
    if(PkgConfig_FOUND)
        pkg_check_modules(${prefix} IMPORTED_TARGET ${module})
    endif()
    if(${prefix}_FOUND)
        target_link_libraries(oss_packing PRIVATE PkgConfig::${prefix})
        target_compile_definitions(oss_packing PUBLIC OSS_HAVE_${name})
        set(_oss_wrappers ${_oss_wrappers} ${module} PARENT_SCOPE)
    elseif(want STREQUAL "ON")
        message(FATAL_ERROR "OSS_WITH_${name} is ON and pkg-config does not find ${module}")
    endif()
endfunction()
oss_wrapper(ZSTD ZSTD libzstd)
oss_wrapper(XZ LZMA liblzma)
if(_oss_wrappers)
    string(REPLACE ";" ", " _oss_wrappers "${_oss_wrappers}")
    message(STATUS "Iq block wrappers: ${_oss_wrappers}")
else()
    message(STATUS "Iq block wrappers: none")
endif()

# The server's parts that need no sockets and no radio (tested on their own).
add_library(oss_parts STATIC src/floor.cpp src/quality.cpp src/blocker.cpp src/clientqueue.cpp src/mux.cpp src/spyserver.cpp src/webui.cpp src/directory.cpp src/budget.cpp src/visitors.cpp src/listening.cpp src/geodb.cpp src/worldmap.cpp src/platform.cpp src/logfile.cpp src/websocket.cpp)
target_link_libraries(oss_parts PUBLIC oss PRIVATE oss_warnings ${CMAKE_DL_LIBS})
if(WIN32)
    target_link_libraries(oss_parts PUBLIC ws2_32 iphlpapi)
endif()

# On Windows the version is also in the file's properties.
function(oss_windows_version target what)
    if(WIN32)
        set(OSS_PROGRAM ${target})
        set(OSS_PROGRAM_TEXT "${what}")
        configure_file(tools/version.rc.in ${target}.rc @ONLY)
        target_sources(${target} PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/${target}.rc)
    endif()
endfunction()

# Cross-platform SpyServer-to-OpenSpyServer bridge (works on Linux, WSL, and Windows).
add_executable(oss-bridge tools/oss-bridge.cpp)
target_link_libraries(oss-bridge PRIVATE oss_parts oss oss_warnings)
target_compile_definitions(oss-bridge PRIVATE OSS_VERSION="${PROJECT_VERSION}")
oss_windows_version(oss-bridge "OpenSpyServer bridge for SDR#")

if(OSS_BUILD_SERVER)
    find_package(Threads REQUIRED)
    # libairspyhf: the Airspy HF+ family. Without it the server still builds, for the other radios.
    find_path(AIRSPYHF_INCLUDE_DIR libairspyhf/airspyhf.h)
    find_library(AIRSPYHF_LIBRARY airspyhf)
    set(AIRSPYHF_NEEDS "" CACHE STRING "What a static libairspyhf needs besides: libusb and the libraries under it")
    add_library(oss_client STATIC src/client.cpp)
    target_link_libraries(oss_client PUBLIC oss PRIVATE oss_parts oss_warnings)
    set(_oss_server_sources src/server.cpp src/mcp.cpp src/announcer.cpp src/device_sim.cpp src/device_airspy.cpp src/device_rtlsdr.cpp src/device_rsp.cpp src/device_pluto.cpp src/health.cpp)
    add_executable(openspyserver ${_oss_server_sources})
    target_link_libraries(openspyserver PRIVATE oss_client oss_parts oss_packing oss oss_warnings Threads::Threads)   # libairspy, librtlsdr, the SDRplay API and libiio are loaded by the program itself
    target_compile_definitions(openspyserver PRIVATE OSS_VERSION="${PROJECT_VERSION}")
    set_source_files_properties(src/mcp.cpp PROPERTIES COMPILE_DEFINITIONS OSS_VERSION="${PROJECT_VERSION}")
    oss_windows_version(openspyserver "OpenSpyServer")
    if(AIRSPYHF_INCLUDE_DIR AND AIRSPYHF_LIBRARY)
        message(STATUS "libairspyhf: ${AIRSPYHF_LIBRARY}")
        target_sources(openspyserver PRIVATE src/device_airspyhf.cpp)
        target_include_directories(openspyserver PRIVATE ${AIRSPYHF_INCLUDE_DIR})
        target_link_libraries(openspyserver PRIVATE ${AIRSPYHF_LIBRARY} ${AIRSPYHF_NEEDS})
        target_compile_definitions(openspyserver PRIVATE OSS_HAVE_AIRSPYHF)
    else()
        message(STATUS "libairspyhf not found: building without the Airspy HF+")
    endif()
    add_executable(oss-cli tools/oss-cli.cpp)
    target_link_libraries(oss-cli PRIVATE oss_client oss_packing oss oss_warnings)
    target_compile_definitions(oss-cli PRIVATE OSS_VERSION="${PROJECT_VERSION}")
    oss_windows_version(oss-cli "OpenSpyServer command-line client")
    install(TARGETS openspyserver oss-cli oss-bridge RUNTIME DESTINATION bin)
endif()

if(OSS_BUILD_TESTS)
    enable_testing()
    function(oss_test name)
        add_executable(${name} tests/${name}.cpp)
        target_link_libraries(${name} PRIVATE oss oss_warnings ${ARGN})
        add_test(NAME ${name} COMMAND ${name})
    endfunction()
    oss_test(test_codec)
    oss_test(test_protocol)
    oss_test(test_parts oss_parts)
    oss_test(test_packing oss_packing)
    add_executable(oss-vectors tools/oss-vectors.cpp)     # writes tests/vectors; not installed
    target_link_libraries(oss-vectors PRIVATE oss_packing oss oss_warnings)
    oss_test(test_vectors oss_packing)
    target_compile_definitions(test_vectors PRIVATE OSS_VECTORS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/vectors")
    if(EMSCRIPTEN)                                        # tests/wasm/run.sh: under node, reading the files where they are
        target_link_options(test_vectors PRIVATE -sNODERAWFS=1 -sALLOW_MEMORY_GROWTH=1)
    endif()
    if(OSS_BUILD_SERVER AND NOT WIN32)                    # these start programs the POSIX way
        oss_test(test_server oss_client oss_packing)
        target_compile_definitions(test_server PRIVATE
            OSS_SERVER_PATH="$<TARGET_FILE:openspyserver>"
            OSS_BRIDGE_PATH="$<TARGET_FILE:oss-bridge>"
            OSS_CLI_PATH="$<TARGET_FILE:oss-cli>")
        add_dependencies(test_server openspyserver oss-bridge oss-cli)

        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")            # it calls from 127.0.0.2 and further, which only Linux has by itself
            oss_test(test_security)
            target_compile_definitions(test_security PRIVATE OSS_SERVER_PATH="$<TARGET_FILE:openspyserver>")
            add_dependencies(test_security openspyserver)
        endif()

        # Every kind of radio: the server with stand-ins for their libraries. The HF+'s library is linked and not loaded,
        # so its stand-in is part of a second server program.
        add_executable(openspyserver_fakehf ${_oss_server_sources} src/device_airspyhf.cpp tests/fake_airspyhf.cpp)
        target_include_directories(openspyserver_fakehf BEFORE PRIVATE tests/fakehf)
        target_link_libraries(openspyserver_fakehf PRIVATE oss_client oss_parts oss_packing oss oss_warnings Threads::Threads ${CMAKE_DL_LIBS})
        target_compile_definitions(openspyserver_fakehf PRIVATE OSS_VERSION="${PROJECT_VERSION}" OSS_HAVE_AIRSPYHF)
        oss_test(test_radios oss_client)
        foreach(fake fake_airspy fake_rtlsdr fake_sdrplay fake_iio)
            add_library(${fake} MODULE tests/${fake}.cpp)
            target_link_libraries(${fake} PRIVATE oss_warnings Threads::Threads)
            target_include_directories(${fake} PRIVATE src)
            add_dependencies(test_radios ${fake})
        endforeach()
        target_compile_definitions(test_radios PRIVATE
            OSS_SERVER_PATH="$<TARGET_FILE:openspyserver>"
            FAKE_HF_SERVER="$<TARGET_FILE:openspyserver_fakehf>"
            FAKE_AIRSPY="$<TARGET_FILE:fake_airspy>"
            FAKE_RTLSDR="$<TARGET_FILE:fake_rtlsdr>"
            FAKE_SDRPLAY="$<TARGET_FILE:fake_sdrplay>"
            FAKE_IIO="$<TARGET_FILE:fake_iio>")
        add_dependencies(test_radios openspyserver openspyserver_fakehf)

        oss_test(test_mcp)
        target_compile_definitions(test_mcp PRIVATE OSS_SERVER_PATH="$<TARGET_FILE:openspyserver>")
        add_dependencies(test_mcp openspyserver)
        oss_test(test_websocket oss_parts oss_packing)
        target_compile_definitions(test_websocket PRIVATE OSS_SERVER_PATH="$<TARGET_FILE:openspyserver>")
        add_dependencies(test_websocket openspyserver)

        oss_test(test_composite oss_client)
        target_compile_definitions(test_composite PRIVATE
            OSS_SERVER_PATH="$<TARGET_FILE:openspyserver>"
            OSS_BRIDGE_PATH="$<TARGET_FILE:oss-bridge>")
        add_dependencies(test_composite openspyserver oss-bridge)
    endif()
endif()
