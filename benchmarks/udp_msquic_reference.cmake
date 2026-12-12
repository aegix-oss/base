# Build only the reference UDP datapath and its external execution support.
# No QUIC connection/TLS traffic is included in this benchmark.
set(BASE_UDP_MSQUIC_SOURCE_DIR "" CACHE PATH "Reference msquic source directory")
if(NOT BASE_UDP_MSQUIC_SOURCE_DIR OR NOT UNIX)
  return()
endif()
enable_language(C)
set(_msquic "${BASE_UDP_MSQUIC_SOURCE_DIR}")
set(_msquic_generated "${CMAKE_CURRENT_BINARY_DIR}/msquic-reference")
file(MAKE_DIRECTORY "${_msquic_generated}")
set(_msquic_sources platform_posix.c platform_worker.c clock.c cgroup.c pcp.c datapath_unix.c)
if(APPLE)
  configure_file("${_msquic}/src/platform/datapath_kqueue.c"
    "${_msquic_generated}/datapath_kqueue.c" COPYONLY)
else()
  list(APPEND _msquic_sources datapath_linux.c datapath_xplat.c datapath_raw_dummy.c)
  configure_file("${_msquic}/src/platform/datapath_epoll.c"
    "${_msquic_generated}/datapath_epoll.c" COPYONLY)
  file(READ "${_msquic}/src/platform/datapath_linux.h" _msquic_linux_header)
  # Align the receive descriptor count with QUICHE/base, not the I/O algorithm.
  string(REGEX REPLACE "#define CXPLAT_MAX_IO_BATCH_SIZE[^\n]*"
    "#define CXPLAT_MAX_IO_BATCH_SIZE 16" _msquic_linux_header "${_msquic_linux_header}")
  file(WRITE "${_msquic_generated}/datapath_linux.h" "${_msquic_linux_header}")
endif()
list(TRANSFORM _msquic_sources PREPEND "${_msquic}/src/platform/")
add_library(base_udp_msquic_reference STATIC ${_msquic_sources}
  udp_msquic_platform.c udp_msquic_adapter.cc)
target_include_directories(base_udp_msquic_reference PRIVATE
  "${_msquic_generated}" "${_msquic}/src/inc" "${_msquic}/src/platform")
target_compile_definitions(base_udp_msquic_reference PRIVATE
  _GNU_SOURCE QUIC_API_ENABLE_PREVIEW_FEATURES=1 QUIC_EVENTS_STUB QUIC_LOGS_STUB
  HAS_SYSCONF HAS__SC_PHYS_PAGES)
target_compile_options(base_udp_msquic_reference PRIVATE
  -fms-extensions -ffunction-sections -fdata-sections)
if(APPLE)
  target_compile_definitions(base_udp_msquic_reference PRIVATE
    CX_PLATFORM_DARWIN HAS_SYSCTL __APPLE_USE_RFC_3542=1)
else()
  target_compile_definitions(base_udp_msquic_reference PRIVATE CX_PLATFORM_LINUX HAS_SENDMMSG)
endif()
target_link_libraries(base_udp_msquic_reference PUBLIC base::base ${CMAKE_DL_LIBS})
target_link_libraries(base_udp_socket_alignment_benchmark PRIVATE base_udp_msquic_reference)
target_compile_definitions(base_udp_socket_alignment_benchmark PRIVATE BASE_UDP_HAS_MSQUIC=1)
set_target_properties(base_udp_msquic_reference PROPERTIES FOLDER "base/benchmarks")
