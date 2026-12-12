# Build the real UDP API and its address/socket helpers from a local checkout.
# No QUIC connection, TLS, or MsQuic worker is included in this comparison.
# Upstream source files remain in the reference checkout and retain licenses.
set(ABSL_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
if(MSVC AND DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
  if(CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "DLL")
    set(ABSL_MSVC_STATIC_RUNTIME OFF CACHE BOOL "" FORCE)
  else()
    set(ABSL_MSVC_STATIC_RUNTIME ON CACHE BOOL "" FORCE)
  endif()
endif()
add_subdirectory("${BASE_UDP_QUICHE_SOURCE_DIR}/third_party/abseil-cpp"
                 "${CMAKE_CURRENT_BINARY_DIR}/udp-absl" EXCLUDE_FROM_ALL)
set(udp_ref "${BASE_UDP_QUICHE_SOURCE_DIR}")
set(udp_overrides "${CMAKE_CURRENT_BINARY_DIR}/udp-quiche-overrides")
file(MAKE_DIRECTORY "${udp_overrides}/quiche_platform_impl")
file(WRITE "${udp_overrides}/quiche_platform_impl/quiche_iovec_impl.h"
  "#pragma once\n#include \"base/iovec.h\"\n")
add_library(base_udp_quiche_reference STATIC
  "${udp_ref}/quiche/quic/core/quic_udp_socket.cc"
  "${udp_ref}/quiche/quic/core/io/socket.cc"
  "${udp_ref}/quiche/common/quiche_ip_address.cc"
  "${udp_ref}/quiche/common/quiche_ip_address_family.cc"
  "${udp_ref}/quiche/common/quiche_socket_address.cc"
  "${udp_ref}/overrides/quiche_platform_impl/quiche_logging_impl.cc"
)
target_include_directories(base_udp_quiche_reference PUBLIC
  "${BASE_INCLUDE_ROOT}"
  "${udp_overrides}"
  "${udp_ref}"
  "${udp_ref}/overrides"
  "${udp_ref}/quiche/common/platform/default"
  "${udp_ref}/third_party/boringssl/include"
)
target_link_libraries(base_udp_quiche_reference PUBLIC
  absl::strings absl::status absl::statusor absl::flat_hash_set
  absl::log absl::check absl::flags absl::str_format)
set_target_properties(base_udp_quiche_reference PROPERTIES FOLDER "base/benchmarks")
if(WIN32)
  target_compile_definitions(base_udp_quiche_reference PUBLIC
    WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0602)
  target_link_libraries(base_udp_quiche_reference PUBLIC ws2_32 mswsock iphlpapi)
endif()
target_compile_definitions(base_udp_socket_benchmark PRIVATE BASE_UDP_BENCH_QUICHE=1)
target_include_directories(base_udp_socket_benchmark BEFORE PRIVATE "${BASE_INCLUDE_ROOT}")
target_link_libraries(base_udp_socket_benchmark PRIVATE base_udp_quiche_reference)
