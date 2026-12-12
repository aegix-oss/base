#ifndef BASE_NETWORK_UDP_SEND_BATCH_H_
#define BASE_NETWORK_UDP_SEND_BATCH_H_

#include <algorithm>

#include "base/network/udp_packet.h"

namespace base {
namespace internal {

// Offload grouping never copies payload. Only equal routes/metadata and one
// contiguous span per packet are grouped. The final segment may be shorter.
// Input must be nonempty. Returns the compatible prefix length, capped at 64
// segments and 65535 total bytes; one means use an ordinary single send.
// This selects candidates only: platform probing and runtime fallback still
// decide whether the OS can send them as one offloaded operation.
inline size_t UdpSegmentCount(std::span<const Datagram> packets) {
  if (packets.size() < 2 || packets[0].buffers.size() != 1 ||
      packets[0].buffers[0].empty()) {
    return 1;
  }
  const auto& first = packets[0];
  const size_t segment = first.buffers[0].size();
  size_t bytes = segment, count = 1;
  while (count < std::min<size_t>(64, packets.size())) {
    const auto& packet = packets[count];
    if (packet.buffers.size() != 1 || packet.buffers[0].empty() ||
        packet.buffers[0].size() > segment || packet.peer != first.peer ||
        packet.source_address != first.source_address ||
        packet.interface_index != first.interface_index ||
        packet.tos != first.tos || packet.hop_limit != first.hop_limit ||
        packet.buffers[0].size() > 65535 - bytes) {
      break;
    }
    bytes += packet.buffers[0].size();
    ++count;
    if (packet.buffers[0].size() != segment) {
      break;
    }
  }
  return count;
}

}  // namespace internal
}  // namespace base

#endif  // BASE_NETWORK_UDP_SEND_BATCH_H_
