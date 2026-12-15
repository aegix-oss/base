#ifndef BASE_NETWORK_SOCKET_TYPES_H_
#define BASE_NETWORK_SOCKET_TYPES_H_

#include <cstddef>
#include <span>

#include "base/network/socket_address.h"
#include "base/status.h"

namespace base {

// Borrowed byte views. Copying a view never copies or retains its payload.
using ConstBuffer = std::span<const std::byte>;
using MutableBuffer = std::span<std::byte>;

// Local transfer progress, shared by stream and datagram send completions.
// Success does not acknowledge delivery to the peer application. TCP may have
// transferred a prefix even on failure/cancellation; UDP completes whole
// packets.
struct SocketTransferResult {
  Status status;
  // Confirmed bytes; inspect before retrying a failed stream operation.
  size_t bytes = 0;
  // errno or Winsock/Win32 error; zero for failures without a native operation.
  int native_error = 0;
};

// Policy for an optional OS facility, not a callback/coroutine mode selector.
// Required means feature availability is required at Open; an individual batch
// still has to satisfy grouping/route restrictions to use send segmentation.
enum class SocketFeature {
  kDisabled,  // Do not enable or use the feature.
  kAuto,      // Probe and use when available; otherwise keep the ordinary path.
  kRequired   // Fail Open if unavailable; do not hide an offload send failure.
};

// Options are copied at Open. All limits are per socket; no implicit worker or
// polling thread is created. Receive payload storage is always 65535 bytes.
struct SocketOptions {
  // AF_INET or AF_INET6. Bind and send destinations must use this family.
  int address_family = AF_INET;
  // IPv6-only socket policy. When false, IPv4 peers use mapped IPv6 addresses;
  // this does not implicitly convert an AF_INET destination passed to Send.
  bool ipv6_only = true;
  // Windows native overlapped completions when the owning loop supports IOCP.
  // Disabled uses that loop's readiness path instead. Both paths support the
  // same callback/coroutine APIs; this is an I/O facility policy, not a mode.
  // Required fails Open on a loop/platform without native completion support.
  SocketFeature native_completion = SocketFeature::kAuto;
  // Requested SO_RCVBUF/SO_SNDBUF sizes, in bytes (> 0). The kernel may clamp
  // or double them. They are kernel queue sizes, independent of the fixed
  // 65535-byte application receive array. Read effective values from
  // SocketCapabilities.
  int receive_buffer_size = 1024 * 1024;
  int send_buffer_size = 1024 * 1024;
  // Admission bounds including in-flight operations and callbacks not delivered
  // yet. A single UDP or TCP Send counts as one batch/operation. Bytes counts
  // payload, not metadata.
  size_t max_pending_send_batches = 128;
  size_t max_pending_send_bytes = 4 * 1024 * 1024;
  // Maximum receive syscall/completion deliveries per dispatch. A coalesced
  // delivery may contain several datagrams. Excess work is deferred, not polled
  // in a busy loop. Must be nonzero.
  size_t receive_budget = 64;
  // Maximum bytes retained from one ordinary datagram (1..65535). The default
  // keeps full-size reception. A smaller value explicitly permits truncation;
  // payload_truncated/original_payload_size report it rather than hiding loss.
  // Linux can partition the same fixed 65535-byte array into multiple slots.
  // Coalescing requires the full-size setting to preserve GRO/URO boundaries.
  size_t max_receive_packet_size = 65535;
  // Maximum native receive batch (1..16), further limited by available slots in
  // the fixed array. 1 forces recvmsg. With the default packet size there is
  // only one slot; 1472 bytes permits the reference QUICHE's 16-packet layout.
  // Unsupported platforms retain single-message receive without a new pool.
  size_t receive_batch_size = 16;
  // Receive metadata requests. Missing/disabled metadata stays std::nullopt in
  // PacketInfo; it must not be mistaken for a zero-valued observation.
  // Destination includes the actual local destination IP for wildcard binds.
  SocketFeature receive_destination = SocketFeature::kAuto;
  // Full IPv4 TOS / IPv6 traffic-class byte (DSCP and ECN together).
  SocketFeature receive_tos = SocketFeature::kDisabled;
  // Received IPv4 TTL / IPv6 hop limit, when supplied by the OS.
  SocketFeature receive_hop_limit = SocketFeature::kDisabled;
  // PacketInfo::dispatch_time uses the EventLoop clock by default. Opt in
  // explicitly for an additional kernel timestamp in its own clock domain.
  SocketFeature receive_timestamp = SocketFeature::kDisabled;
  // Kernel cumulative socket-drop counter, when the OS reports one.
  SocketFeature receive_drop_counter = SocketFeature::kDisabled;

  // UDP batch offload policies. Linux uses GSO/GRO; Windows uses USO/URO.
  // Segmentation groups compatible nonempty single-span packets; differing
  // routes/metadata or buffer shapes retain ordinary send semantics.
  SocketFeature send_segmentation = SocketFeature::kDisabled;
  // Coalesced receives are split into views in Storage, never copied to a pool.
  SocketFeature receive_coalescing = SocketFeature::kDisabled;
  // TCP only: disable Nagle for interactive traffic and enable OS keepalive.
  // Keepalive intervals use OS defaults; neither option starts a library timer.
  bool tcp_no_delay = true;
  bool keep_alive = false;
};

// Facilities enabled for this socket, plus actual kernel limits.
// Shared by UDP and TCP; datagram-specific flags remain false for TCP.
// False may mean unsupported, explicitly disabled, or disabled after fallback.
struct SocketCapabilities {
  // Native multi-message send/receive, distinct from segmentation/coalescing.
  // Native send batching can have shape restrictions and can fall back at run
  // time. Linux native receive batching requires enough fixed-buffer slots for
  // the configured max_receive_packet_size; it is independent of GRO/URO.
  bool native_batch_send = false;
  bool native_batch_receive = false;
  // OS offload configuration succeeded. A particular interface/route may still
  // reject a send; Auto then disables the fast path and retries unsent packets.
  bool send_segmentation = false;
  bool receive_coalescing = false;
  // Availability of each requested receive-metadata facility. These flags do
  // not guarantee that every packet contains that ancillary field.
  bool receive_destination = false;
  bool receive_tos = false;
  bool receive_hop_limit = false;
  bool receive_timestamp = false;
  bool receive_drop_counter = false;
  // True for native overlapped IOCP; false for readiness-based backends.
  bool native_completion = false;
  // Effective SO_RCVBUF/SO_SNDBUF bytes returned by getsockopt after Open.
  int receive_buffer_size = 0;
  int send_buffer_size = 0;
};

}  // namespace base

#endif  // BASE_NETWORK_SOCKET_TYPES_H_
