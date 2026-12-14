foreach(name IN ITEMS hash_map callback timer udp_socket tcp_socket)
  add_executable(base_${name}_benchmark ${name}_benchmark.cc)
  set_target_properties(base_${name}_benchmark PROPERTIES FOLDER "base/benchmarks")
  target_link_libraries(base_${name}_benchmark PRIVATE base::base)
endforeach()

option(BASE_BUILD_IO_COMPARE "Build isolated base/Boost.Asio/Asio CPU comparisons" OFF)
if(BASE_BUILD_IO_COMPARE)
  add_subdirectory(io_compare)
endif()

# Optional comparison against the actual, locally built QUICHE UDP API.
# Supply its existing include directories/libraries; base never depends on it.
set(BASE_UDP_QUICHE_INCLUDE_DIRS "" CACHE STRING "QUICHE benchmark include directories")
set(BASE_UDP_QUICHE_LIBRARIES "" CACHE STRING "QUICHE benchmark libraries")
set(BASE_UDP_QUICHE_SOCKET_SOURCE "" CACHE FILEPATH "Current QUICHE quic_udp_socket.cc to compile for comparison")
set(BASE_UDP_QUICHE_SOURCE_DIR "" CACHE PATH "Local rquic checkout for building the actual QUICHE UDP comparison")
if(BASE_UDP_QUICHE_SOURCE_DIR)
  include(udp_quiche_reference.cmake)
  include(udp_rquic_reference.cmake)
elseif(BASE_UDP_QUICHE_LIBRARIES)
  target_compile_definitions(base_udp_socket_benchmark PRIVATE BASE_UDP_BENCH_QUICHE=1)
  # The reference checkout may also contain an older base/ directory.
  target_include_directories(base_udp_socket_benchmark BEFORE PRIVATE
    "${BASE_INCLUDE_ROOT}" ${BASE_UDP_QUICHE_INCLUDE_DIRS})
  target_link_libraries(base_udp_socket_benchmark PRIVATE ${BASE_UDP_QUICHE_LIBRARIES})
  if(BASE_UDP_QUICHE_SOCKET_SOURCE)
    target_sources(base_udp_socket_benchmark PRIVATE "${BASE_UDP_QUICHE_SOCKET_SOURCE}")
  endif()
endif()
