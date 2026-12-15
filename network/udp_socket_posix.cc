#if defined(__APPLE__) && !defined(__APPLE_USE_RFC_3542)
#define __APPLE_USE_RFC_3542
#endif
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <netinet/in.h>
#include <netinet/udp.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <cerrno>
#include <cstring>

#include "base/check.h"
#include "base/compiler.h"
#include "base/network/udp_send_batch.h"
#include "base/network/udp_socket.h"

namespace base {

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && \
    !defined(__clang__) && !defined(__ANDROID__)
#define BASE_UDP_PLAIN_BATCH 1
#else
#define BASE_UDP_PLAIN_BATCH 0
#endif

#if BASE_LINUX_ARM32_GCC || BASE_UDP_PLAIN_BATCH
#define BASE_UDP_PLAIN_DECODE 1
#else
#define BASE_UDP_PLAIN_DECODE 0
#endif

struct UdpSocket::Platform {
#if defined(__linux__)
  bool plain_receive = false;
#endif
  sockaddr_storage peer{};
  iovec receive_iov{};
  msghdr receive_message{};
  alignas(cmsghdr) std::array<std::byte, 512> receive_control;
#if defined(__linux__) && (!defined(__ANDROID__) || __ANDROID_API__ >= 21)
  struct Batch {
    std::array<mmsghdr, 16> messages{};
    std::array<sockaddr_storage, 16> peers;
    std::array<iovec, 16> buffers;
    alignas(cmsghdr) std::array<std::array<std::byte, 512>, 16> controls;
    size_t capacity = 0;
    size_t count = 0;
  };

  // Descriptors/control metadata only; all payload slots share receive_buffer_.
  std::unique_ptr<Batch> batch;
#endif
};

void UdpSocket::PlatformDeleter::operator()(Platform* value) const noexcept {
  delete value;
}

namespace {

Status DecodeInfo(msghdr& message,
                  uint16_t port,
                  size_t& segment,
                  PacketInfo& info) {
  for (auto* c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
    if (c->cmsg_len < CMSG_LEN(0)) {
      return DataLossError("invalid UDP control header");
    }
    const size_t size = c->cmsg_len - CMSG_LEN(0);
    const auto* data = CMSG_DATA(c);
#ifdef IP_PKTINFO
    if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO &&
        size >= sizeof(in_pktinfo)) {
      in_pktinfo value;
      std::memcpy(&value, data, sizeof(value));
      info.local_address = SocketAddress(IpAddress(value.ipi_addr), port);
      info.interface_index = value.ipi_ifindex;
    }
#elif defined(IP_RECVDSTADDR)
    if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVDSTADDR &&
        size >= sizeof(in_addr)) {
      in_addr value;
      std::memcpy(&value, data, sizeof(value));
      info.local_address = SocketAddress(IpAddress(value), port);
    }
#endif
#ifdef IPV6_PKTINFO
    if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO &&
        size >= sizeof(in6_pktinfo)) {
      in6_pktinfo value;
      std::memcpy(&value, data, sizeof(value));
      const uint32_t scope =
          IN6_IS_ADDR_LINKLOCAL(&value.ipi6_addr) ? value.ipi6_ifindex : 0;
      info.local_address =
          SocketAddress(IpAddress(value.ipi6_addr), port, scope);
      info.interface_index = value.ipi6_ifindex;
    }
#endif
    if (c->cmsg_level == IPPROTO_IP &&
#if defined(__APPLE__)
        c->cmsg_type == IP_RECVTOS && size >= 1) {
#else
        c->cmsg_type == IP_TOS && size >= 1) {
#endif
      info.tos = *data;
    }
    if (c->cmsg_level == IPPROTO_IP && (c->cmsg_type == IP_TTL
#if defined(__APPLE__)
                                        || c->cmsg_type == IP_RECVTTL
#endif
                                        )) {
      if (size >= sizeof(int)) {
        int value;
        std::memcpy(&value, data, sizeof(value));
        info.hop_limit = static_cast<uint8_t>(value);
      } else if (size) {
        info.hop_limit = *data;
      }
    }
#ifdef IPV6_TCLASS
    if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_TCLASS &&
        size >= sizeof(int)) {
      int value;
      std::memcpy(&value, data, sizeof(value));
      info.tos = static_cast<uint8_t>(value);
    }
#endif
#ifdef IPV6_HOPLIMIT
    if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_HOPLIMIT &&
        size >= sizeof(int)) {
      int value;
      std::memcpy(&value, data, sizeof(value));
      info.hop_limit = static_cast<uint8_t>(value);
    }
#endif
#ifdef SO_TIMESTAMPNS
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMPNS &&
        size >= sizeof(timespec)) {
      timespec value;
      std::memcpy(&value, data, sizeof(value));
      info.kernel_receive_time = PacketInfo::KernelTimestamp{
          PacketInfo::KernelTimestamp::ClockDomain::kSystemRealtime,
          static_cast<int64_t>(value.tv_sec) * 1000000000 + value.tv_nsec};
    }
#endif
#ifdef SO_RXQ_OVFL
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_RXQ_OVFL &&
        size >= sizeof(uint32_t)) {
      uint32_t value;
      std::memcpy(&value, data, sizeof(value));
      info.drop_counter = value;
    }
#endif
#if defined(__linux__) && defined(UDP_GRO)
    if (c->cmsg_level == IPPROTO_UDP && c->cmsg_type == UDP_GRO &&
        size >= sizeof(uint16_t)) {
      uint16_t value;
      std::memcpy(&value, data, sizeof(value));
      if (!value) {
        return DataLossError("zero UDP GRO segment");
      }
      segment = value;
    }
#endif
  }

  return {};
}

// Initialize only control bytes submitted to the kernel, including padding.
// The unused tail is never exposed through msg_controllen.
int PopulateSendControl(const Datagram& packet,
                        int family,
                        size_t segment_size,
                        std::span<std::byte> control,
                        msghdr& message) {
  message.msg_control = control.data();
  message.msg_controllen = 0;
  auto add = [&](int level, int type, const auto& value) {
    const size_t offset = message.msg_controllen;
    BASE_CHECK(offset + CMSG_SPACE(sizeof(value)) <= control.size());
    std::memset(control.data() + offset, 0, CMSG_SPACE(sizeof(value)));
    auto* c = reinterpret_cast<cmsghdr*>(control.data() + offset);
    c->cmsg_level = level;
    c->cmsg_type = type;
    c->cmsg_len = CMSG_LEN(sizeof(value));
    std::memcpy(CMSG_DATA(c), &value, sizeof(value));
    message.msg_controllen += CMSG_SPACE(sizeof(value));
  };
  if (packet.source_address || packet.interface_index) {
    if (family == AF_INET) {
#ifdef IP_PKTINFO
      in_pktinfo value{};
      if (packet.source_address) {
        std::memcpy(&value.ipi_spec_dst, packet.source_address->data(),
                    sizeof(in_addr));
      }
      value.ipi_ifindex = packet.interface_index.value_or(0);
      add(IPPROTO_IP, IP_PKTINFO, value);
#elif defined(IP_SENDSRCADDR)
      if (packet.interface_index) {
        return ENOTSUP;
      }
      in_addr value{};
      std::memcpy(&value, packet.source_address->data(), sizeof(value));
      add(IPPROTO_IP, IP_SENDSRCADDR, value);
#else
      return ENOTSUP;
#endif
    } else {
      in6_pktinfo value{};
      if (packet.source_address) {
        std::memcpy(&value.ipi6_addr, packet.source_address->data(),
                    sizeof(in6_addr));
      }
      value.ipi6_ifindex =
          packet.interface_index.value_or(packet.peer.scope_id());
      add(IPPROTO_IPV6, IPV6_PKTINFO, value);
    }
  }
  if (packet.tos) {
    const int value = *packet.tos;
    add(family == AF_INET ? IPPROTO_IP : IPPROTO_IPV6,
        family == AF_INET ? IP_TOS : IPV6_TCLASS, value);
  }
  if (packet.hop_limit) {
    const int value = *packet.hop_limit;
    add(family == AF_INET ? IPPROTO_IP : IPPROTO_IPV6,
        family == AF_INET ? IP_TTL : IPV6_HOPLIMIT, value);
  }
#if defined(__linux__) && defined(UDP_SEGMENT)
  if (segment_size) {
    const uint16_t segment = static_cast<uint16_t>(segment_size);
    add(IPPROTO_UDP, UDP_SEGMENT, segment);
  }
#else
  BASE_DCHECK_EQ(segment_size, 0u);
#endif
  if (!message.msg_controllen) {
    message.msg_control = nullptr;
  }
  return 0;
}

}  // namespace

Status UdpSocket::PlatformOpen() {
  auto status = Socket::PlatformOpen(Type::kUdp);
  if (!status.ok()) {
    return status;
  }
  platform_.reset(new Platform);
  // These addresses and capacities remain stable until the socket is closed.
  // recvmsg only changes name/control lengths and flags, reset below each read.
  auto& receive = *platform_;
  receive.receive_iov = {receive_buffer_.data(),
                         options_.max_receive_packet_size};
  receive.receive_message.msg_name = &receive.peer;
  receive.receive_message.msg_iov = &receive.receive_iov;
  receive.receive_message.msg_iovlen = 1;
  receive.receive_message.msg_control = receive.receive_control.data();
  int destination = -1, tos = -1, ttl = -1;
  const int level =
      options_.address_family == AF_INET ? IPPROTO_IP : IPPROTO_IPV6;
  if (options_.address_family == AF_INET) {
#ifdef IP_PKTINFO
    destination = IP_PKTINFO;
#elif defined(IP_RECVDSTADDR)
    destination = IP_RECVDSTADDR;
#endif
#ifdef IP_RECVTOS
    tos = IP_RECVTOS;
#endif
#ifdef IP_RECVTTL
    ttl = IP_RECVTTL;
#endif
  } else {
#ifdef IPV6_RECVPKTINFO
    destination = IPV6_RECVPKTINFO;
#endif
#ifdef IPV6_RECVTCLASS
    tos = IPV6_RECVTCLASS;
#endif
#ifdef IPV6_RECVHOPLIMIT
    ttl = IPV6_RECVHOPLIMIT;
#endif
  }
  status = EnableOption(options_.receive_destination, level, destination,
                        capabilities_.receive_destination);
  if (!status.ok()) {
    return status;
  }
  status =
      EnableOption(options_.receive_tos, level, tos, capabilities_.receive_tos);
  if (!status.ok()) {
    return status;
  }
  status = EnableOption(options_.receive_hop_limit, level, ttl,
                        capabilities_.receive_hop_limit);
  if (!status.ok()) {
    return status;
  }
  int timestamp = -1, drop = -1, gro = -1;
#ifdef SO_TIMESTAMPNS
  timestamp = SO_TIMESTAMPNS;
#endif
#ifdef SO_RXQ_OVFL
  drop = SO_RXQ_OVFL;
#endif
#if defined(__linux__) && defined(UDP_GRO)
  gro = UDP_GRO;
#endif
  status = EnableOption(options_.receive_timestamp, SOL_SOCKET, timestamp,
                        capabilities_.receive_timestamp);
  if (!status.ok()) {
    return status;
  }
  status = EnableOption(options_.receive_drop_counter, SOL_SOCKET, drop,
                        capabilities_.receive_drop_counter);
  if (!status.ok()) {
    return status;
  }
  status = EnableOption(options_.receive_coalescing, IPPROTO_UDP, gro,
                        capabilities_.receive_coalescing);
  if (!status.ok()) {
    return status;
  }
#if defined(__linux__) && (!defined(__ANDROID__) || __ANDROID_API__ >= 21)
  // Zero-message probes perform no network I/O and do not consume data. Header
  // availability alone does not establish kernel/seccomp support at run time.
  capabilities_.native_batch_send =
      sendmmsg(fd_, nullptr, 0, MSG_DONTWAIT) == 0;
  const auto slots =
      std::min(options_.receive_batch_size,
               receive_buffer_.size() / options_.max_receive_packet_size);
  if (slots > 1 && recvmmsg(fd_, nullptr, 0, MSG_DONTWAIT, nullptr) == 0) {
    platform_->batch = std::make_unique<Platform::Batch>();
    platform_->batch->capacity = slots;
    for (size_t i = 0; i < slots; ++i) {
      auto& batch = *platform_->batch;
      batch.buffers[i] = {
          receive_buffer_.data() + i * options_.max_receive_packet_size,
          options_.max_receive_packet_size};
      auto& message = batch.messages[i].msg_hdr;
      message.msg_name = &batch.peers[i];
      message.msg_iov = &batch.buffers[i];
      message.msg_iovlen = 1;
      message.msg_control = batch.controls[i].data();
    }
    capabilities_.native_batch_receive = true;
  }
#endif
#if defined(__linux__) && defined(UDP_SEGMENT)
  if (options_.send_segmentation != SocketFeature::kDisabled) {
    const int disabled = 0;
    capabilities_.send_segmentation =
        setsockopt(fd_, IPPROTO_UDP, UDP_SEGMENT, &disabled,
                   sizeof(disabled)) == 0;
  }
#endif
  if (!capabilities_.send_segmentation &&
      options_.send_segmentation == SocketFeature::kRequired) {
    return UnimplementedError(
        "segmented UDP send is not available on this path");
  }
#if defined(__linux__)
  // Linux recvfrom with MSG_TRUNC reports the original datagram length.
  // Keep recvmsg whenever a control message can carry requested metadata.
  platform_->plain_receive =
      !capabilities_.receive_destination && !capabilities_.receive_tos &&
      !capabilities_.receive_hop_limit && !capabilities_.receive_timestamp &&
      !capabilities_.receive_drop_counter && !capabilities_.receive_coalescing;
#endif
  return {};
}

UdpSocket::IoResult UdpSocket::TryReceive() {
  auto& n = *platform_;
#if defined(__linux__) && (!defined(__ANDROID__) || __ANDROID_API__ >= 21)
  if (n.batch) {
    auto& batch = *n.batch;
    batch.count = 0;
#if BASE_UDP_PLAIN_BATCH
    // A subscription can switch to one-shot reads on the same socket.
    // Recompute this per call and restore control capacity for those reads.
    const bool plain = n.plain_receive && receive_;
#endif
    for (size_t i = 0; i < batch.capacity; ++i) {
      auto& message = batch.messages[i].msg_hdr;
      message.msg_namelen = sizeof(batch.peers[i]);
#if BASE_UDP_PLAIN_BATCH
      message.msg_controllen = plain ? 0 : batch.controls[i].size();
#else
      message.msg_controllen = batch.controls[i].size();
#endif
      message.msg_flags = 0;
    }
    int count;
    do {
      count = recvmmsg(fd_, batch.messages.data(),
                       static_cast<unsigned>(batch.capacity),
                       MSG_DONTWAIT | MSG_TRUNC, nullptr);
    } while (count < 0 && errno == EINTR);
    if (count >= 0) {
      batch.count = static_cast<size_t>(count);
      return {IoResult::kComplete};
    }
    const int error = errno;
    if (error != ENOSYS && error != EOPNOTSUPP) {
      return {error == EAGAIN || error == EWOULDBLOCK ? IoResult::kBlocked
                                                      : IoResult::kComplete,
              error};
    }
    // Old kernels may lack the syscall despite newer libc headers.
    n.batch.reset();
    capabilities_.native_batch_receive = false;
#if BASE_UDP_PLAIN_DECODE
    // A plain recvfrom may now reuse a slot previously filled by recvmmsg.
    storage_.packets.front() = {};
#endif
  }
#endif
  auto& message = n.receive_message;
  message.msg_namelen = sizeof(n.peer);
  message.msg_controllen = n.receive_control.size();
  message.msg_flags = 0;
  ssize_t count;
#if defined(__linux__)
  if (n.plain_receive) {
    message.msg_controllen = 0;
    do {
      count =
          recvfrom(fd_, receive_buffer_.data(),
                   options_.max_receive_packet_size, MSG_DONTWAIT | MSG_TRUNC,
                   reinterpret_cast<sockaddr*>(&n.peer), &message.msg_namelen);
    } while (count < 0 && errno == EINTR);
    if (count > static_cast<ssize_t>(options_.max_receive_packet_size)) {
      message.msg_flags = MSG_TRUNC;
    }
  } else
#endif
    do {
      count = recvmsg(fd_, &message,
                      MSG_DONTWAIT
#if defined(__linux__)
                          | MSG_TRUNC
#endif
      );
    } while (count < 0 && errno == EINTR);
  if (count >= 0) {
    return {IoResult::kComplete, 0, static_cast<size_t>(count)};
  }
  const int error = errno;
  return {error == EAGAIN || error == EWOULDBLOCK ? IoResult::kBlocked
                                                  : IoResult::kComplete,
          error};
}

UdpSocket::IoResult UdpSocket::TrySend(const Datagram& packet,
                                       size_t segment_size,
                                       bool /*allow_pending*/) {
  if (packet.buffers.size() > 1 || segment_size || packet.source_address ||
      packet.interface_index || packet.tos || packet.hop_limit) {
    return TrySendMessage(packet, segment_size);
  }
  const auto buffer =
      packet.buffers.empty() ? ConstBuffer{} : packet.buffers[0];
  const auto peer = packet.peer.ToNative();
  ssize_t bytes;
  do {
    bytes = sendto(fd_, buffer.data(), buffer.size(), MSG_DONTWAIT,
                   reinterpret_cast<const sockaddr*>(&peer),
                   static_cast<socklen_t>(packet.peer.native_size()));
  } while (bytes < 0 && errno == EINTR);
  if (bytes >= 0) {
    return {IoResult::kComplete, 0, static_cast<size_t>(bytes)};
  }
  const int error = errno;
  return {error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS
              ? IoResult::kBlocked
              : IoResult::kComplete,
          error};
}

UdpSocket::IoResult UdpSocket::TrySendMessage(const Datagram& packet,
                                              size_t segment_size) {
  std::array<iovec, 64> buffers;
  size_t count = 0;
  for (auto buffer : packet.buffers) {
    buffers[count++] = {const_cast<std::byte*>(buffer.data()), buffer.size()};
  }
  // The kernel only reads msg_iovlen initialized entries.
  if (!count) {
    buffers[count++] = {nullptr, 0};
  }
  auto peer = packet.peer.ToNative();
  alignas(cmsghdr) std::array<std::byte, 256> control;
  msghdr message{};
  message.msg_name = &peer;
  message.msg_namelen = static_cast<socklen_t>(packet.peer.native_size());
  message.msg_iov = buffers.data();
  message.msg_iovlen = count;
  if (const int error = PopulateSendControl(packet, options_.address_family,
                                            segment_size, control, message)) {
    return {IoResult::kComplete, error};
  }
  ssize_t bytes;
  do {
    bytes = sendmsg(fd_, &message, MSG_DONTWAIT);
  } while (bytes < 0 && errno == EINTR);
  if (bytes >= 0) {
    return {IoResult::kComplete, 0, static_cast<size_t>(bytes)};
  }
  const int error = errno;
  return {error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS
              ? IoResult::kBlocked
              : IoResult::kComplete,
          error};
}

UdpSocket::IoResult UdpSocket::TrySendBatch(std::span<const Datagram> packets,
                                            size_t& count) {
  count = 1;
  if (capabilities_.send_segmentation) {
    const size_t grouped = internal::UdpSegmentCount(packets);
    if (grouped > 1) {
      std::array<ConstBuffer, 64> buffers;
      for (size_t i = 0; i < grouped; ++i) {
        buffers[i] = packets[i].buffers[0];
      }
      auto combined = packets[0];
      combined.buffers = {buffers.data(), grouped};
      auto result = TrySend(combined, buffers[0].size());
      if (result.kind == IoResult::kComplete &&
          UnsupportedSegmentation(result.error) &&
          options_.send_segmentation == SocketFeature::kAuto) {
        capabilities_.send_segmentation = false;
      } else {
        count = grouped;
        return result;
      }
    }
  }
#if defined(__linux__) && (!defined(__ANDROID__) || __ANDROID_API__ >= 21)
  if (capabilities_.native_batch_send && packets.size() > 1) {
    std::array<mmsghdr, 16> messages;
    std::array<iovec, 16> buffers;
    std::array<sockaddr_storage, 16> peers;
    alignas(cmsghdr) std::array<std::array<std::byte, 256>, 16> controls;
    size_t grouped = 0;
    for (; grouped < std::min(packets.size(), messages.size()); ++grouped) {
      const auto& packet = packets[grouped];
      if (packet.buffers.size() > 1) {
        break;
      }
      buffers[grouped] =
          packet.buffers.empty()
              ? iovec{nullptr, 0}
              : iovec{const_cast<std::byte*>(packet.buffers[0].data()),
                      packet.buffers[0].size()};
      peers[grouped] = packet.peer.ToNative();
      auto& message = messages[grouped].msg_hdr;
      message = {};
      message.msg_name = &peers[grouped];
      message.msg_namelen = static_cast<socklen_t>(packet.peer.native_size());
      message.msg_iov = &buffers[grouped];
      message.msg_iovlen = 1;
      const auto& first = packets[0];
      if (grouped && packet.source_address == first.source_address &&
          packet.interface_index == first.interface_index &&
          packet.tos == first.tos && packet.hop_limit == first.hop_limit &&
          packet.peer.scope_id() == first.peer.scope_id()) {
        message.msg_control = messages[0].msg_hdr.msg_control;
        message.msg_controllen = messages[0].msg_hdr.msg_controllen;
      } else if (PopulateSendControl(packet, options_.address_family, 0,
                                     controls[grouped], message)) {
        // Let the single-message path report the first unsupported packet.
        break;
      }
    }
    if (grouped > 1) {
      int sent;
      do {
        sent = sendmmsg(fd_, messages.data(), static_cast<unsigned>(grouped),
                        MSG_DONTWAIT);
      } while (sent < 0 && errno == EINTR);
      if (sent > 0) {
        count = static_cast<size_t>(sent);
        size_t bytes = 0;
        for (size_t i = 0; i < count; ++i) {
          bytes += messages[i].msg_len;
        }
        return {IoResult::kComplete, 0, bytes};
      }
      if (sent < 0 && errno != ENOSYS && errno != EOPNOTSUPP) {
        const int error = errno;
        return {error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS
                    ? IoResult::kBlocked
                    : IoResult::kComplete,
                error};
      }
      if (sent < 0) {
        capabilities_.native_batch_send = false;
      }
      // No confirmed prefix: single-send diagnoses the first unsent packet.
      // A positive prefix above is never resubmitted.
    }
  }
#endif
  return TrySend(packets[0]);
}

Status UdpSocket::DecodeReceive(int error, size_t bytes) {
  if (error) {
    return SocketError(error, "UDP receive");
  }
  auto decode = [&](msghdr& message, size_t length,
                    ConstBuffer payload) -> Status {
    size_t segment = 0;
    PacketInfo info;
    if (message.msg_controllen) {
      auto status = DecodeInfo(message, local_.port(), segment, info);
      if (!status.ok()) {
        return status;
      }
    }
    std::optional<size_t> original;
#if defined(__linux__)
    if (message.msg_flags & MSG_TRUNC)
      original = length;
#endif
    return StoreReceive(
        length, static_cast<sockaddr*>(message.msg_name), message.msg_namelen,
        info, message.msg_flags & MSG_TRUNC, message.msg_flags & MSG_CTRUNC,
        segment, original, payload);
  };
#if defined(__linux__) && (!defined(__ANDROID__) || __ANDROID_API__ >= 21)
  if (platform_->batch) {
    auto& batch = *platform_->batch;
#if BASE_UDP_PLAIN_BATCH
    // The socket's metadata settings are immutable. These slots never carry
    // ancillary data or GRO segments, including after a one-shot receive.
    if (platform_->plain_receive && receive_) {
      const auto now = loop_.clock().Now();
      const size_t size = options_.max_receive_packet_size;
      for (size_t i = 0; i < batch.count; ++i) {
        const auto& message = batch.messages[i];
        auto address = SocketAddress::FromNative(
            static_cast<sockaddr*>(message.msg_hdr.msg_name),
            message.msg_hdr.msg_namelen);
        if (!address.ok()) {
          return address.status();
        }
        auto& packet = storage_.packets[i];
        const size_t copied = std::min<size_t>(message.msg_len, size);
        packet.payload = std::span(receive_buffer_).subspan(i * size, copied);
        packet.peer = *address;
        packet.info.dispatch_time = now;
        if (local_.host().IsInitialized() && !packet.info.local_address) {
          const auto any =
              local_.host().IsIPv4() ? IpAddress::Any4() : IpAddress::Any6();
          if (!(local_.host() == any)) {
            packet.info.local_address = local_;
          }
        }
        packet.payload_truncated = copied < message.msg_len;
        packet.control_truncated = message.msg_hdr.msg_flags & MSG_CTRUNC;
        packet.original_payload_size = message.msg_len;
      }
      storage_.count = batch.count;
      return {};
    }
#endif
    for (size_t i = 0; i < batch.count; ++i) {
      const auto status =
          decode(batch.messages[i].msg_hdr, batch.messages[i].msg_len,
                 std::span(receive_buffer_)
                     .subspan(i * options_.max_receive_packet_size,
                              options_.max_receive_packet_size));
      if (!status.ok()) {
        return status;
      }
    }
    return {};
  }
#endif
#if BASE_UDP_PLAIN_DECODE
  if (platform_->plain_receive) {
    // recvfrom cannot deliver ancillary data or GRO segments. The bound
    // address is fixed, so only the peer, time and payload vary per read.
    const auto& message = platform_->receive_message;
    auto address = SocketAddress::FromNative(
        static_cast<sockaddr*>(message.msg_name), message.msg_namelen);
    if (!address.ok()) {
      return address.status();
    }
    const size_t copied = std::min(bytes, options_.max_receive_packet_size);
    auto& packet = storage_.packets.front();
    packet.payload = std::span(receive_buffer_).first(copied);
    packet.peer = *address;
    packet.info.dispatch_time = loop_.clock().Now();
    if (local_.host().IsInitialized() && !packet.info.local_address) {
      const auto any =
          local_.host().IsIPv4() ? IpAddress::Any4() : IpAddress::Any6();
      if (!(local_.host() == any)) {
        packet.info.local_address = local_;
      }
    }
    packet.payload_truncated = copied < bytes;
    packet.original_payload_size = bytes;
    storage_.count = 1;
    return {};
  }
#endif
  return decode(platform_->receive_message, bytes, {});
}

bool UdpSocket::TransientSendError(int error) {
  return error == ENOBUFS;
}

bool UdpSocket::UnsupportedSegmentation(int error) {
  return error == EINVAL || error == ENOPROTOOPT || error == EOPNOTSUPP ||
         error == EIO;
}

}  // namespace base
