cmake_minimum_required(VERSION 3.19)
project(base LANGUAGES CXX)

if(NOT DEFINED CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 17)
elseif(CMAKE_CXX_STANDARD LESS 17)
  message(FATAL_ERROR "base requires C++17 or newer")
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BASE_BUILD_TESTS "Build base tests" OFF)
option(BASE_BUILD_EXAMPLES "Build base examples" OFF)

find_package(Threads REQUIRED)
if(NOT TARGET absl::absl_check)
  include(cmake/absl.cmake)
endif()

add_library(base STATIC
  buffer_pool.cc
  byte_reader.cc
  byte_writer.cc
  clock.cc
  event_loop.cc
  scoped_task.cc
  task_scheduler.cc
  thread_utils.cc
  timer.cc
)
add_library(base::base ALIAS base)
target_include_directories(base
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
)
target_compile_features(base
  PUBLIC
    cxx_std_17
)
target_link_libraries(base
  PUBLIC
    Threads::Threads
    absl::absl_check
    absl::absl_log
    absl::any_invocable
    absl::flat_hash_map
    absl::optional
    absl::status
    absl::statusor
    absl::strings
    absl::time
)

if(WIN32)
  target_sources(base
    PRIVATE
      iocp_event_loop.cc
      wfmo_event_loop.cc
      win32_socket_events.cc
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
  )
elseif(APPLE)
  target_sources(base
    PRIVATE
      kqueue_event_loop.cc
  )
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
  target_sources(base
    PRIVATE
      epoll_event_loop.cc
  )
  include(CheckCXXSymbolExists)
  check_cxx_symbol_exists(getrandom "sys/random.h" BASE_HAVE_GETRANDOM)
  if(NOT BASE_HAVE_GETRANDOM)
    target_sources(base
      PRIVATE
        getrandom_compat.cc
    )
  endif()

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
