#include <winsock2.h>

#include <mswsock.h>

#include <cstring>

#include "base/check.h"
#include "base/iocp_event_loop.h"
#include "base/network/socket_completion.h"
#include "base/network/udp_send_batch.h"
#include "base/network/udp_socket.h"

namespace base {

struct UdpSocket::Platform {
  using Operation = internal::SocketCompletion<Platform>;

  UdpSocket* socket = nullptr;
  LPFN_WSARECVMSG receive_message = nullptr;
  LPFN_WSASENDMSG send_message = nullptr;
  Operation receive;
  Operation send;
  size_t dispatching = 0;
  sockaddr_storage peer{};
  int peer_length = sizeof(peer);
  WSABUF receive_buffer{};
  WSAMSG received{};
  DWORD receive_flags = 0;
  alignas(WSACMSGHDR) std::array<std::byte, 512> receive_control;
  sockaddr_storage send_peer{};
  std::array<WSABUF, 64> send_buffers;
  WSAMSG sent{};
  alignas(WSACMSGHDR) std::array<std::byte, 256> send_control;

  void Completed(Operation::Kind kind, int error, size_t bytes) {
    if (kind == Operation::kReceive) {
      if (!receive_message) {
        received.dwFlags = receive_flags;
      }
      socket->ReceiveCompleted(error, bytes);
    } else {
      socket->SendCompleted(error, bytes);
    }
  }

  void Close() { socket->Close(); }

  void AfterCompletion() {
    // A completed read can rearm directly after the native guard retires.
    // Preserve queued work, closing and nested dispatch for subscriptions.
    if (socket->receive_ready_ &&
        (socket->receive_once_ ||
         (socket->receive_ && !socket->closing_ && !dispatching &&
          !socket->pumping_ && !socket->pump_task_.IsPending()))) {
      socket->Pump();
    } else {
      socket->Notify();
    }
  }

  void InitializeOperation(Operation& operation, Operation::Kind kind) {
    operation.Initialize(*this, kind);
  }
};

void UdpSocket::PlatformDeleter::operator()(Platform* value) const noexcept {
  delete value;
}

Status UdpSocket::PlatformOpen() {
  auto status = Socket::PlatformOpen(Type::kUdp);
  if (!status.ok()) {
    return status;
  }
  platform_.reset(new Platform);
  auto& n = *platform_;
  n.socket = this;
  DWORD returned;
  GUID receive_id = WSAID_WSARECVMSG;
  WSAIoctl(fd_, SIO_GET_EXTENSION_FUNCTION_POINTER, &receive_id,
           sizeof(receive_id), &n.receive_message, sizeof(n.receive_message),
           &returned, nullptr, nullptr);
  GUID send_id = WSAID_WSASENDMSG;
  WSAIoctl(fd_, SIO_GET_EXTENSION_FUNCTION_POINTER, &send_id, sizeof(send_id),
           &n.send_message, sizeof(n.send_message), &returned, nullptr,
           nullptr);
  const bool ipv4 = options_.address_family == AF_INET;
  status = EnableOption(
      options_.receive_destination, ipv4 ? IPPROTO_IP : IPPROTO_IPV6,
      ipv4 ? IP_PKTINFO : IPV6_PKTINFO, capabilities_.receive_destination,
      n.receive_message != nullptr);
  if (!status.ok()) {
    return status;
  }
  int tos = -1, hop = -1;
#ifdef IP_RECVTOS
  if (ipv4) {
    tos = IP_RECVTOS;
  }
#endif
#ifdef IPV6_RECVTCLASS
  if (!ipv4) {
    tos = IPV6_RECVTCLASS;
  }
#endif
#ifdef IP_RECVTTL
  if (ipv4) {
    hop = IP_RECVTTL;
  }
#endif
#ifdef IPV6_RECVHOPLIMIT
  if (!ipv4) {
    hop = IPV6_RECVHOPLIMIT;
  }
#endif
  status =
      EnableOption(options_.receive_tos, ipv4 ? IPPROTO_IP : IPPROTO_IPV6, tos,
                   capabilities_.receive_tos, n.receive_message != nullptr);
  if (!status.ok()) {
    return status;
  }
  status = EnableOption(
      options_.receive_hop_limit, ipv4 ? IPPROTO_IP : IPPROTO_IPV6, hop,
      capabilities_.receive_hop_limit, n.receive_message != nullptr);
  if (!status.ok()) {
    return status;
  }
  if (options_.receive_timestamp == SocketFeature::kRequired ||
      options_.receive_drop_counter == SocketFeature::kRequired) {
    return UnimplementedError(
        "required UDP feature unavailable on this Windows path");
  }
  if (options_.send_segmentation != SocketFeature::kDisabled) {
    const DWORD disabled = 0;
    // UDP_SEND_MSG_SIZE (2): probe availability without setting a default.
    capabilities_.send_segmentation =
        n.send_message && setsockopt(fd_, IPPROTO_UDP, 2,
                                     reinterpret_cast<const char*>(&disabled),
                                     sizeof(disabled)) == 0;
    if (!capabilities_.send_segmentation &&
        options_.send_segmentation == SocketFeature::kRequired) {
      return UnimplementedError("UDP send segmentation unavailable");
    }
  }
  if (options_.receive_coalescing != SocketFeature::kDisabled) {
    const DWORD size = static_cast<DWORD>(receive_buffer_.size());
    // UDP_RECV_MAX_COALESCED_SIZE / UDP_COALESCED_INFO (SDK compatibility).
    capabilities_.receive_coalescing =
        n.receive_message &&
        setsockopt(fd_, IPPROTO_UDP, 3, reinterpret_cast<const char*>(&size),
                   sizeof(size)) == 0;
    if (!capabilities_.receive_coalescing &&
        options_.receive_coalescing == SocketFeature::kRequired) {
      return UnimplementedError("UDP receive coalescing unavailable");
    }
  }
  // Select WSARecvFrom once, after optional features have been negotiated.
  // Coalesced datagrams still need WSARecvMsg for the segment size.
  if (!capabilities_.receive_destination && !capabilities_.receive_tos &&
      !capabilities_.receive_hop_limit && !capabilities_.receive_coalescing) {
    n.receive_message = nullptr;
  }
  n.InitializeOperation(n.receive, Platform::Operation::kReceive);
  n.InitializeOperation(n.send, Platform::Operation::kSend);
  return {};
}

UdpSocket::IoResult UdpSocket::TryReceive() {
  auto& n = *platform_;
  BASE_DCHECK(!n.receive.pending);
  n.receive_buffer = {static_cast<ULONG>(options_.max_receive_packet_size),
                      reinterpret_cast<char*>(receive_buffer_.data())};
  n.receive.completion.overlapped = {};
  DWORD bytes = 0;
  auto* overlapped =
      completion_loop_ ? &n.receive.completion.overlapped : nullptr;
  int result;
  if (n.receive_message) {
    n.received = {};
    n.received.name = reinterpret_cast<sockaddr*>(&n.peer);
    n.received.namelen = sizeof(n.peer);
    n.received.lpBuffers = &n.receive_buffer;
    n.received.dwBufferCount = 1;
    n.received.Control = {static_cast<ULONG>(n.receive_control.size()),
                          reinterpret_cast<char*>(n.receive_control.data())};
    result =
        n.receive_message(fd_, &n.received, completion_loop_ ? nullptr : &bytes,
                          overlapped, nullptr);
  } else {
    n.receive_flags = 0;
    n.peer_length = sizeof(n.peer);
    result = WSARecvFrom(fd_, &n.receive_buffer, 1,
                         completion_loop_ ? nullptr : &bytes, &n.receive_flags,
                         reinterpret_cast<sockaddr*>(&n.peer), &n.peer_length,
                         overlapped, nullptr);
    n.received.dwFlags = n.receive_flags;
  }
  const int error = result == 0 ? 0 : WSAGetLastError();
  if (completion_loop_ && (result == 0 || error == WSA_IO_PENDING)) {
    n.receive.pending = true;
    return {IoResult::kPending};
  }
  return {error == WSAEWOULDBLOCK ? IoResult::kBlocked : IoResult::kComplete,
          error, bytes};
}

UdpSocket::IoResult UdpSocket::TrySend(const Datagram& packet,
                                       size_t segment_size,
                                       bool allow_pending) {
  auto& n = *platform_;
  BASE_DCHECK(!n.send.pending);
  size_t count = 0;
  for (auto buffer : packet.buffers) {
    if (buffer.empty()) {
      continue;
    }
    n.send_buffers[count++] = {
        static_cast<ULONG>(buffer.size()),
        reinterpret_cast<char*>(const_cast<std::byte*>(buffer.data()))};
  }
  if (!count) {
    n.send_buffers[count++] = {0,
                               reinterpret_cast<char*>(n.send_control.data())};
  }
  n.send_peer = packet.peer.ToNative();
  n.sent = {};
  n.sent.name = reinterpret_cast<sockaddr*>(&n.send_peer);
  n.sent.namelen = static_cast<int>(packet.peer.native_size());
  n.sent.lpBuffers = n.send_buffers.data();
  n.sent.dwBufferCount = static_cast<DWORD>(count);
  n.sent.Control.buf = reinterpret_cast<char*>(n.send_control.data());
  auto add = [&](int level, int type, const auto& value) {
    const size_t offset = n.sent.Control.len;
    BASE_CHECK(offset + WSA_CMSG_SPACE(sizeof(value)) <= n.send_control.size());
    auto* c = reinterpret_cast<WSACMSGHDR*>(n.send_control.data() + offset);
    c->cmsg_level = level;
    c->cmsg_type = type;
    c->cmsg_len = WSA_CMSG_LEN(sizeof(value));
    std::memcpy(WSA_CMSG_DATA(c), &value, sizeof(value));
    n.sent.Control.len += static_cast<ULONG>(WSA_CMSG_SPACE(sizeof(value)));
  };
  if (packet.source_address || packet.interface_index || packet.tos ||
      packet.hop_limit) {
    if (!n.send_message) {
      return {IoResult::kComplete, WSAEOPNOTSUPP};
    }
  }
  if (packet.source_address || packet.interface_index) {
    if (options_.address_family == AF_INET) {
      IN_PKTINFO value{};
      if (packet.source_address) {
        std::memcpy(&value.ipi_addr, packet.source_address->data(),
                    sizeof(in_addr));
      }
      value.ipi_ifindex = packet.interface_index.value_or(0);
      add(IPPROTO_IP, IP_PKTINFO, value);
    } else {
      IN6_PKTINFO value{};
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
    add(options_.address_family == AF_INET ? IPPROTO_IP : IPPROTO_IPV6,
        options_.address_family == AF_INET ? IP_TOS : IPV6_TCLASS, value);
  }
  if (packet.hop_limit) {
    const int value = *packet.hop_limit;
    add(options_.address_family == AF_INET ? IPPROTO_IP : IPPROTO_IPV6,
        options_.address_family == AF_INET ? IP_TTL : IPV6_HOPLIMIT, value);
  }
  if (segment_size) {
    const DWORD segment = static_cast<DWORD>(segment_size);
    add(IPPROTO_UDP, 2, segment);  // UDP_SEND_MSG_SIZE.
  }
  n.send.completion.overlapped = {};
  if (!n.sent.Control.len) {
    n.sent.Control.buf = nullptr;
  }
  auto* overlapped = completion_loop_ && allow_pending
                         ? &n.send.completion.overlapped
                         : nullptr;
  DWORD bytes = 0;
  const int result =
      n.send_message
          ? n.send_message(fd_, &n.sent, 0, &bytes, overlapped, nullptr)
          : WSASendTo(fd_, n.send_buffers.data(), static_cast<DWORD>(count),
                      &bytes, 0, reinterpret_cast<sockaddr*>(&n.send_peer),
                      n.sent.namelen, overlapped, nullptr);
  const int error = result == 0 ? 0 : WSAGetLastError();
  if (overlapped && (result == 0 || error == WSA_IO_PENDING)) {
    n.send.pending = true;
    return {IoResult::kPending};
  }
  return {error == WSAEWOULDBLOCK || error == WSAENOBUFS ? IoResult::kBlocked
                                                         : IoResult::kComplete,
          error, bytes};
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
  return TrySend(packets[0]);
}

void UdpSocket::PlatformCancelReceive() {
  if (platform_) {
    platform_->receive.Cancel(fd_);
  }
}

void UdpSocket::PlatformCancelSend() {
  if (platform_) {
    platform_->send.Cancel(fd_);
  }
}

bool UdpSocket::NativePending() const {
  if (!platform_) {
    return false;
  }
  return ReceivePending() || SendPending() || platform_->dispatching;
}

bool UdpSocket::ReceivePending() const {
  return platform_ && platform_->receive.pending;
}

bool UdpSocket::SendPending() const {
  return platform_ && platform_->send.pending;
}

Status UdpSocket::DecodeReceive(int error, size_t bytes) {
  const bool truncated = error == WSAEMSGSIZE || error == ERROR_MORE_DATA;
  if (error && !truncated) {
    return SocketError(
        error, platform_->receive_message ? "WSARecvMsg" : "WSARecvFrom");
  }
  auto& n = *platform_;
  auto& message = n.received;
  PacketInfo info;
  size_t segment = 0;
  if (n.receive_message) {
    for (auto* c = WSA_CMSG_FIRSTHDR(&message); c;
         c = WSA_CMSG_NXTHDR(&message, c)) {
      if (c->cmsg_len < WSA_CMSG_LEN(0)) {
        return DataLossError("invalid UDP control header");
      }
      const auto size = c->cmsg_len - WSA_CMSG_LEN(0);
      const auto* data = WSA_CMSG_DATA(c);
      if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO &&
          size >= sizeof(IN_PKTINFO)) {
        IN_PKTINFO value;
        std::memcpy(&value, data, sizeof(value));
        info.local_address =
            SocketAddress(IpAddress(value.ipi_addr), local_.port());
        info.interface_index = value.ipi_ifindex;
      }
      if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO &&
          size >= sizeof(IN6_PKTINFO)) {
        IN6_PKTINFO value;
        std::memcpy(&value, data, sizeof(value));
        const uint32_t scope =
            IN6_IS_ADDR_LINKLOCAL(&value.ipi6_addr) ? value.ipi6_ifindex : 0;
        info.local_address =
            SocketAddress(IpAddress(value.ipi6_addr), local_.port(), scope);
        info.interface_index = value.ipi6_ifindex;
      }
      if ((c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS) ||
          (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_TCLASS)) {
        if (size >= sizeof(int)) {
          int value;
          std::memcpy(&value, data, sizeof(value));
          info.tos = static_cast<uint8_t>(value);
        } else if (size) {
          info.tos = *data;
        }
      }
      if ((c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL) ||
          (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_HOPLIMIT)) {
        if (size >= sizeof(int)) {
          int value;
          std::memcpy(&value, data, sizeof(value));
          info.hop_limit = static_cast<uint8_t>(value);
        }
      }
      if (c->cmsg_level == IPPROTO_UDP && c->cmsg_type == 3 &&
          size >= sizeof(DWORD)) {
        DWORD value;
        std::memcpy(&value, data, sizeof(value));
        if (!value) {
          return DataLossError("zero UDP URO segment");
        }
        segment = value;
      }
    }
  }
  return StoreReceive(bytes, reinterpret_cast<sockaddr*>(&n.peer),
                      n.receive_message ? message.namelen : n.peer_length, info,
                      truncated || (message.dwFlags & MSG_TRUNC),
                      message.dwFlags & MSG_CTRUNC, segment);
}

bool UdpSocket::TransientSendError(int error) {
  return error == WSAENOBUFS;
}

bool UdpSocket::UnsupportedSegmentation(int error) {
  return error == WSAEINVAL || error == WSAENOPROTOOPT ||
         error == WSAEOPNOTSUPP || error == ERROR_INVALID_PARAMETER ||
         error == ERROR_NOT_SUPPORTED;
}

}  // namespace base
