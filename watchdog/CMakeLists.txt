cmake_minimum_required(VERSION 2.8.12)
project(idge_watchdog CXX)

# ---------------------------------------------------------------------------
# Standalone project: no Qt, no OpenSSL, no third-party packages, no sources
# from the parent idge tree.  Only C++ + the platform socket library.
#
# Toolchain compatibility:
#   - modern compilers  -> C++17
#   - GCC 4.8 / CentOS7 -> C++11 fallback (portable server code is C++11-clean)
# CMake compatibility: 2.8.12 (no -S/-B, no INTERFACE library, no
# target_compile_features, no add_compile_definitions, no Threads::Threads).
# ---------------------------------------------------------------------------
if(CMAKE_VERSION VERSION_LESS "3.8")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++11")
    set(WD_STD "11")
else()
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(WD_STD "17")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------------------
# One source tree, two roles.  Pick the role at CONFIGURE time:
#
#   device (RK3588 / aarch64):  cmake -S watchdog -B build -DWD_ROLE=device
#   server (x86_64 / any):      cmake -S watchdog -B build -DWD_ROLE=server
#   both / debug:               cmake -S watchdog -B build -DWD_ROLE=all
#
# On old CMake (2.8.x) use the classic form: mkdir build && cd build && cmake .. -DWD_ROLE=server
# ---------------------------------------------------------------------------
set(WD_ROLE "all" CACHE STRING "Build role: device | server | all")
if(NOT WD_ROLE MATCHES "^(device|server|all)$")
    message(FATAL_ERROR "WD_ROLE must be device, server or all (got '${WD_ROLE}')")
endif()

if(WD_ROLE STREQUAL "device")
    set(_wd_device_default ON)
    set(_wd_server_default OFF)
elseif(WD_ROLE STREQUAL "server")
    set(_wd_device_default OFF)
    set(_wd_server_default ON)
else()
    set(_wd_device_default ON)
    set(_wd_server_default ON)
endif()

option(WD_BUILD_DEVICE "Build idge-watchdog (Linux / POSIX only)" ${_wd_device_default})
option(WD_BUILD_SERVER "Build idge-ws-server (Linux and Windows)" ${_wd_server_default})
option(WD_BUILD_TESTS  "Build dependency-free smoke tests" ON)

if(CMAKE_VERSION VERSION_LESS "3.1")
    # CMake 2.8 FindThreads mis-detects pthread.h on some CentOS 7 hosts;
    # linking -lpthread directly is sufficient for g++ 4.8 std::thread.
    set(WD_THREAD_LIBS -lpthread)
else()
    find_package(Threads REQUIRED)
    set(WD_THREAD_LIBS Threads::Threads)
endif()

if(MSVC)
    set(WD_WARN /W3)
    add_definitions(-D_CRT_SECURE_NO_WARNINGS -DNOMINMAX -DWIN32_LEAN_AND_MEAN)
else()
    set(WD_WARN -Wall -Wextra)
endif()

# Shared code is header-only (inline).  Each executable is a single .cpp.
# No INTERFACE target: that would require CMake >= 3.0.
function(wd_configure_target target)
    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/common
        ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(${target} ${WD_THREAD_LIBS})
    if(WIN32)
        target_link_libraries(${target} ws2_32)
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Server: portable (POSIX sockets or Winsock2).
# ---------------------------------------------------------------------------
if(WD_BUILD_SERVER)
    add_executable(idge-ws-server server/main.cpp)
    wd_configure_target(idge-ws-server)
    install(TARGETS idge-ws-server RUNTIME DESTINATION bin)
endif()

# ---------------------------------------------------------------------------
# Device watchdog: Linux only (fork/execve/setpgid, /proc, statvfs, fsync).
# ---------------------------------------------------------------------------
if(WD_BUILD_DEVICE)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(idge-watchdog device/main.cpp)
        wd_configure_target(idge-watchdog)
        set_target_properties(idge-watchdog PROPERTIES COMPILE_DEFINITIONS WD_LINUX_DEVICE=1)
        install(TARGETS idge-watchdog RUNTIME DESTINATION bin)
    else()
        message(STATUS "idge-watchdog skipped: requires Linux (CMAKE_SYSTEM_NAME=${CMAKE_SYSTEM_NAME})")
    endif()
endif()

# ---------------------------------------------------------------------------
# Tests: only standard C++ and the socket layer, no board dependencies.
# ---------------------------------------------------------------------------
if(WD_BUILD_TESTS)
    enable_testing()
    add_executable(watchdog-tests tests/smoke_test.cpp)
    wd_configure_target(watchdog-tests)
    add_test(NAME watchdog-smoke COMMAND watchdog-tests)
endif()

install(FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/config/watchdog.example.json
    ${CMAKE_CURRENT_SOURCE_DIR}/config/server.example.json
    ${CMAKE_CURRENT_SOURCE_DIR}/config/version.example.json
    ${CMAKE_CURRENT_SOURCE_DIR}/deploy/idge-watchdog.service
    DESTINATION share/idge-watchdog)

message(STATUS "idge_watchdog: C++${WD_STD}, build=${CMAKE_BUILD_TYPE}, system=${CMAKE_SYSTEM_NAME}")
message(STATUS "  role=${WD_ROLE} -> device=${WD_BUILD_DEVICE}, server=${WD_BUILD_SERVER}, tests=${WD_BUILD_TESTS}")
