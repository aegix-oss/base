cmake_minimum_required(VERSION 3.19)

# Select a compiler only on the first native, standalone Linux configure.
# Respect the caller's toolchain, environment and existing build directory.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR
   AND CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux"
   AND NOT DEFINED CMAKE_SYSTEM_NAME AND NOT DEFINED CMAKE_CXX_COMPILER
   AND NOT DEFINED CMAKE_TOOLCHAIN_FILE AND NOT DEFINED ENV{CMAKE_TOOLCHAIN_FILE}
   AND NOT DEFINED ENV{CXX})
  cmake_host_system_information(RESULT base_host_arch QUERY OS_PLATFORM)
  if(base_host_arch STREQUAL "x86_64")
    find_program(base_clangxx NAMES clang++)
    if(base_clangxx)
      set(CMAKE_CXX_COMPILER "${base_clangxx}" CACHE FILEPATH "C++ compiler")
    endif()
    unset(base_clangxx CACHE)
  endif()
endif()

project(base LANGUAGES CXX)

set_property(GLOBAL PROPERTY USE_FOLDERS ON)
set_property(GLOBAL PROPERTY PREDEFINED_TARGETS_FOLDER "cmake")

if(NOT DEFINED CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 20)
elseif(CMAKE_CXX_STANDARD LESS 20)
  message(FATAL_ERROR "base requires C++20 or newer")
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BASE_BUILD_TESTS "Build base tests" OFF)
option(BASE_BUILD_EXAMPLES "Build base examples" OFF)
option(BASE_BUILD_BENCHMARKS "Build dependency migration microbenchmarks" OFF)
option(BASE_USE_FMT "Use an installed fmt package instead of std::format" OFF)
option(BASE_ENABLE_COROUTINES "Enable corral-backed coroutine APIs" ON)

if(BASE_ENABLE_COROUTINES)
  include(cmake/corral.cmake)
endif()

find_package(Threads REQUIRED)
if(BASE_USE_FMT)
  find_package(fmt CONFIG REQUIRED)
else()
  include(CheckCXXSourceCompiles)
  check_cxx_source_compiles("#include <format>\nint main() { return std::format(\"{}\", 1).empty(); }"
    BASE_HAVE_STD_FORMAT)
  if(NOT BASE_HAVE_STD_FORMAT)
    message(FATAL_ERROR "base requires C++20 std::format support; upgrade the standard library or set BASE_USE_FMT=ON with an installed fmt package")
  endif()
endif()

add_library(base STATIC
  buffer_pool.cc
  byte_reader.cc
  byte_writer.cc
  clock.cc
  check.cc
  event_loop.cc
  executor.cc
  task.cc
  delayed_task.cc
  delayed_task_scheduler.cc
  scheduled_task.cc
  logging.cc
  status.cc
  random.cc
  network/network_monitor.cc
  network/network_snapshot.cc
  network/dns_resolver.cc
  network/socket.cc
  network/socket_address.cc
  network/tcp_socket.cc
  task_processor.cc
  task_scheduler.cc
  thread_utils.cc
  timer.cc
  timer_scheduler.cc
  network/udp_socket.cc
)

set_target_properties(base PROPERTIES
  FOLDER "base"
)

add_library(base::base ALIAS base)

if(BASE_ENABLE_COROUTINES)
  target_sources(base PRIVATE
    coroutine/dns_awaiter.cc
    coroutine/network_monitor_awaiter.cc
    coroutine/spawn_scope.cc
    coroutine/this_coro.cc
    coroutine/timer_awaiter.cc
    coroutine/tcp_awaiter.cc
    coroutine/udp_awaiter.cc
  )
  target_link_libraries(base PUBLIC base::corral)
  target_compile_definitions(base PUBLIC BASE_ENABLE_COROUTINES=1)
else()
  target_compile_definitions(base PUBLIC BASE_ENABLE_COROUTINES=0)
endif()

target_compile_features(base
  PUBLIC
    cxx_std_20
)

get_filename_component(BASE_INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

target_include_directories(base 
  PUBLIC
    $<BUILD_INTERFACE:${BASE_INCLUDE_ROOT}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_link_libraries(base
  PUBLIC
    Threads::Threads
)

if(BASE_USE_FMT)
  target_compile_definitions(base PUBLIC BASE_USE_FMT=1)
  target_link_libraries(base PUBLIC fmt::fmt)
endif()

if(WIN32)
  target_sources(base
    PRIVATE
      iocp_event_loop.cc
      wfmo_event_loop.cc
      win32_socket_events.cc
      network/tcp_socket_win.cc
      network/udp_socket_win.cc
  )
  target_compile_definitions(base
    PUBLIC
      NOMINMAX
      WIN32_LEAN_AND_MEAN
  )
  target_link_libraries(base
    PUBLIC
      ws2_32
      mswsock
      bcrypt
      iphlpapi
  )
elseif(APPLE)
  target_sources(base
    PRIVATE
      kqueue_event_loop.cc
      network/tcp_socket_posix.cc
      network/udp_socket_posix.cc
  )
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
  target_sources(base
    PRIVATE
      epoll_event_loop.cc
      network/tcp_socket_posix.cc
      network/udp_socket_posix.cc
  )
  include(CheckCXXSymbolExists)
  option(BASE_FORCE_TIMERFD "Use timerfd for timed epoll waits" OFF)
  if(NOT BASE_FORCE_TIMERFD)
    check_cxx_symbol_exists(epoll_pwait2 "sys/epoll.h" BASE_HAVE_EPOLL_PWAIT2)
    if(BASE_HAVE_EPOLL_PWAIT2)
      target_compile_definitions(base
        PRIVATE
          BASE_HAVE_EPOLL_PWAIT2=1
      )
    elseif(CMAKE_SIZEOF_VOID_P EQUAL 8)
      include(CheckCXXSourceCompiles)
      check_cxx_source_compiles([=[
        #include <linux/time_types.h>
        #include <sys/syscall.h>
        #include <unistd.h>
        int main() {
          __kernel_timespec timeout{};
          return syscall(__NR_epoll_pwait2, -1, nullptr, 0, &timeout, nullptr, 0);
        }
      ]=] BASE_HAVE_EPOLL_PWAIT2_SYSCALL)
      if(BASE_HAVE_EPOLL_PWAIT2_SYSCALL)
        target_compile_definitions(base
          PRIVATE
            BASE_HAVE_EPOLL_PWAIT2_SYSCALL=1
        )
      endif()
    endif()
  endif()
else()
  message(FATAL_ERROR "No base event loop backend for ${CMAKE_SYSTEM_NAME}")
endif()

if(MSVC)
  target_compile_options(base
    PUBLIC
      /EHsc
      /utf-8
  )
endif()

if(BASE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
if(BASE_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()
if(BASE_BUILD_BENCHMARKS)
  add_subdirectory(benchmarks)
endif()
