#ifndef BASE_NETWORK_UDP_PACKET_H_
#define BASE_NETWORK_UDP_PACKET_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "base/network/socket_address.h"
#include "base/network/socket_types.h"
#include "base/status.h"
#include "base/timestamp.h"

namespace base {

// Description of ONE logical UDP datagram, possibly scattered across spans.
// Send/SendBatch copy this description and the buffers array at admission; the
// referenced byte arrays remain the caller's responsibility until completion.
struct Datagram {
  // Concatenated in order into one datagram; an empty range sends zero bytes.
  std::span<const ConstBuffer> buffers;
  // Remote endpoint, including an IPv6 scope ID when the address needs one.
  SocketAddress peer;
  // Optional source IP / egress interface override. Unspecified lets the OS
  // select the route. Unsupported per-packet controls report a send error.
  std::optional<IpAddress> source_address;
  std::optional<uint32_t> interface_index;
  // Full traffic-class byte (DSCP/ECN), not just the ECN bits.
  std::optional<uint8_t> tos;
  // IPv4 TTL or IPv6 hop limit for this packet.
  std::optional<uint8_t> hop_limit;
};

// Owned metadata values accompanying a borrowed receive payload. Optional
// fields distinguish unavailable metadata from legitimate zero-valued data.
struct PacketInfo {
  // Kernel timestamp and its explicit clock domain. Do not subtract it from an
  // EventLoop Timestamp without an explicit clock-domain conversion.
  struct KernelTimestamp {
    enum class ClockDomain { kSystemRealtime, kSystemMonotonic };
    ClockDomain clock_domain = ClockDomain::kSystemRealtime;
    int64_t nanoseconds = 0;
  };

  // Actual destination IP + bound local port when pktinfo is available. For a
  // concrete bind the bound endpoint is a fallback; wildcard alone is not an
  // observed destination and therefore remains absent without ancillary data.
  std::optional<SocketAddress> local_address;
  // Ingress interface index, when supplied by the receive control message.
  std::optional<uint32_t> interface_index;
  // Received traffic class and TTL/hop-limit, respectively.
  std::optional<uint8_t> tos;
  std::optional<uint8_t> hop_limit;
  // Time sampled from the owning EventLoop clock when processing the message.
  // Datagrams in one native batch, including coalesced segments, share it.
  Timestamp dispatch_time = Timestamp::Zero();
  // Empty by default. SocketOptions::receive_timestamp enables collection
  // where supported, independently of dispatch_time.
  std::optional<KernelTimestamp> kernel_receive_time;
  // Kernel cumulative socket drop counter; may wrap at 32 bits and may only be
  // attached after a drop. Absence does not establish that no packets were
  // lost.
  std::optional<uint32_t> drop_counter;
  // True when payload was split from a GRO/URO message into logical datagrams.
  bool from_coalesced_receive = false;
};

// One descriptor owned by UdpSocket::Storage. Only payload is a view; peer and
// info are values. Copying this struct keeps metadata but NOT the payload
// alive.
struct ReceivedDatagram {
  // Bytes in the socket's fixed receive_buffer_; never owned by this
  // descriptor.
  ConstBuffer payload;
  // Source endpoint, preserving an IPv6 source scope when supplied by the OS.
  SocketAddress peer;
  PacketInfo info;
  // The OS discarded payload/control bytes. Applications must not silently
  // treat a truncated payload as the complete UDP message. Truncated coalesced
  // messages are rejected because their segment boundaries may be unreliable.
  bool payload_truncated = false;
  bool control_truncated = false;
  // Exact original size only when known. On an untruncated packet equals
  // payload.size(); truncation without an OS-reported full length yields
  // nullopt.
  std::optional<size_t> original_payload_size;
};

// A view, not a lease. Callback results expire on callback return. Coroutine
// results expire on the next accepted receive or Close, whichever comes first.
class ReceiveBatch {
 public:
  // Construct an empty view, without allocating receive storage.
  ReceiveBatch() noexcept = default;

  // Borrow an existing descriptor range; the caller supplies its lifetime.
  explicit ReceiveBatch(std::span<const ReceivedDatagram> packets) noexcept
      : packets_(packets) {}

  // Iterate descriptors in delivery order. Neither range nor payload is copied.
  auto packets() const noexcept { return packets_; }

  // Test whether the descriptor range contains no datagrams (not whether a
  // datagram has a zero-length payload).
  bool empty() const noexcept { return packets_.empty(); }

  // Number of logical datagrams, after any GRO/URO segmentation.
  size_t size() const noexcept { return packets_.size(); }

 private:
  std::span<const ReceivedDatagram> packets_;
};

// Final result for one logical datagram. Success means accepted by the local
// network stack, not delivery/acknowledgment by the remote application.
using DatagramSendResult = SocketTransferResult;

// Owning result: unlike ReceiveBatch this vector and its Status values may be
// retained freely. Callback Send uses DatagramSendResult; coroutine async_send
// returns this type with one element to share the batch awaiter implementation.
struct SendBatchResult {
  // Admission error or first failed packet, including an empty rejected batch.
  Status status;
  // One element per input datagram, including failures after a successful
  // prefix. Inspect individual entries before retrying; never resend successes.
  std::vector<DatagramSendResult> packets;
};

}  // namespace base

#endif  // BASE_NETWORK_UDP_PACKET_H_
