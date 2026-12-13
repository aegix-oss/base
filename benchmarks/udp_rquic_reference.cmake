# Compile the reference project's actual Socket/reader/writer. Only adapt the
# older base task/status/clock spellings in a build-directory copy; keep its
# receive loop, batch size, buffers and syscall selection unchanged.
set(udp_socket_ref "${CMAKE_CURRENT_BINARY_DIR}/rquic-socket-reference")
file(MAKE_DIRECTORY "${udp_socket_ref}/rquic/quiche")
foreach(file IN ITEMS socket.h socket.cc clock.cc)
  file(READ "${udp_ref}/rquic/quiche/${file}" contents)
  string(REPLACE "base::PostedTask" "base::ScopedDelayedTask" contents "${contents}")
  string(REPLACE ".IgnoreError()" ".ok()" contents "${contents}")
  if(file STREQUAL "clock.cc")
    string(REPLACE "#include \"absl/time/time.h\""
      "#include \"absl/time/time.h\"\n#include \"absl/time/clock.h\"" contents "${contents}")
    string(REPLACE "base::Clock::Get()->WallNow()" "absl::Now()" contents "${contents}")
  endif()
  set(destination "${udp_socket_ref}/rquic/quiche/${file}")
  set(previous "")
  if(EXISTS "${destination}")
    file(READ "${destination}" previous)
  endif()
  if(NOT previous STREQUAL contents)
    file(WRITE "${destination}" "${contents}")
  endif()
endforeach()

# Extract the original UDP packet-view value types verbatim. Compiling the
# entire packet translation unit also pulls unrelated QUIC connection/frame
# symbols into MSVC static-library links. These slices contain no I/O changes.
file(READ "${udp_ref}/quiche/quic/core/quic_packets.cc" packet_source)
function(udp_reference_slice begin end output)
  string(FIND "${packet_source}" "${begin}" first)
  string(FIND "${packet_source}" "${end}" last)
  if(first LESS 0 OR last LESS_EQUAL first)
    message(FATAL_ERROR "Reference packet-view layout changed; review extraction")
  endif()
  math(EXPR length "${last} - ${first}")
  string(SUBSTRING "${packet_source}" ${first} ${length} slice)
  set(${output} "${slice}" PARENT_SCOPE)
endfunction()
udp_reference_slice("QuicData::QuicData(" "QuicPacket::QuicPacket(" data_source)
udp_reference_slice("QuicEncryptedPacket::QuicEncryptedPacket(" "absl::string_view QuicPacket::AssociatedData(" view_source)
file(WRITE "${udp_socket_ref}/packet_views.cc"
  "// Extracted verbatim from the reference QUICHE quic_packets.cc (BSD license).\n#include <algorithm>\n#include <cstring>\n#include \"quiche/quic/core/quic_packets.h\"\n#include \"quiche/common/platform/api/quiche_logging.h\"\nnamespace quic {\n${data_source}\n${view_source}\n}\n")

add_library(base_udp_rquic_reference STATIC
  "${udp_socket_ref}/rquic/quiche/socket.cc"
  "${udp_socket_ref}/rquic/quiche/clock.cc"
  "${udp_ref}/quiche/quic/core/quic_default_packet_writer.cc"
  "${udp_ref}/quiche/quic/core/quic_packet_reader.cc"
  "${udp_socket_ref}/packet_views.cc"
  "${udp_ref}/quiche/common/platform/default/quiche_platform_impl/quiche_flags_impl.cc"
)
target_include_directories(base_udp_rquic_reference BEFORE PUBLIC
  "${BASE_INCLUDE_ROOT}" "${udp_socket_ref}")
target_link_libraries(base_udp_rquic_reference PUBLIC
  base::base base_udp_quiche_reference absl::time)
set_target_properties(base_udp_rquic_reference PROPERTIES FOLDER "base/benchmarks")

add_executable(base_udp_socket_alignment_benchmark udp_socket_alignment_benchmark.cc)
target_link_libraries(base_udp_socket_alignment_benchmark PRIVATE base_udp_rquic_reference)
set_target_properties(base_udp_socket_alignment_benchmark PROPERTIES FOLDER "base/benchmarks")
# Retain the UDP functions from the original QUIC packet translation unit,
# without linking unused connection/crypto code into this UDP-only benchmark.
if(MSVC)
  target_sources(base_udp_rquic_reference PRIVATE
    "${udp_ref}/rquic/quiche/windows_uso_batch_writer.cc")
  target_compile_options(base_udp_rquic_reference PRIVATE /Gy /Gw)
  target_link_options(base_udp_socket_alignment_benchmark PRIVATE /OPT:REF)
  target_link_libraries(base_udp_rquic_reference PUBLIC qwave)
else()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(base_udp_rquic_reference PRIVATE
      "${udp_ref}/quiche/quic/core/batch_writer/quic_batch_writer_base.cc"
      "${udp_ref}/quiche/quic/core/batch_writer/quic_batch_writer_buffer.cc"
      "${udp_ref}/quiche/quic/core/batch_writer/quic_sendmmsg_batch_writer.cc"
      "${udp_ref}/quiche/quic/core/quic_linux_socket_utils.cc"
      "${udp_ref}/quiche/quic/core/quic_syscall_wrapper.cc"
      "${udp_ref}/quiche/quic/core/quic_types.cc")
  endif()
  target_compile_options(base_udp_rquic_reference PRIVATE -ffunction-sections -fdata-sections)
  if(APPLE)
    target_compile_definitions(base_udp_socket_alignment_benchmark PRIVATE __APPLE_USE_RFC_3542=1)
    target_link_options(base_udp_socket_alignment_benchmark PRIVATE -Wl,-dead_strip)
  else()
    target_link_options(base_udp_socket_alignment_benchmark PRIVATE -Wl,--gc-sections)
  endif()
endif()

include("${CMAKE_CURRENT_LIST_DIR}/udp_msquic_reference.cmake")
