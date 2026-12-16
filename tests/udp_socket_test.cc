#include "base/network/udp_socket.h"

#include <array>
#include <cerrno>
#include <cstring>
#include <iostream>

#include "base/executor.h"
#include "base/tests/test_support.h"

#if BASE_ENABLE_COROUTINES
#include "base/coroutine/coroutine.h"

namespace coro = base::coro;
#endif

namespace base {

class UdpSocketTestPeer {
 public:
#if defined(__linux__) && defined(__x86_64__) && defined(__clang__) && \
    !defined(__ANDROID__) && defined(__cpp_rtti)
  static void BlockWriter(UdpSocket& socket) { socket.BlockSend(EAGAIN); }
  static bool WriteBlocked(UdpSocket& socket) { return socket.send_blocked_; }
#endif
  static std::unique_ptr<UdpSocket> Open(EventLoop& loop) {
    auto socket = std::unique_ptr<UdpSocket>(new UdpSocket(loop, {}));
    REQUIRE_OK(socket->PlatformOpen());
    return socket;
  }
};

}  // namespace base

namespace {

base::SocketAddress Loopback(int family) {
  base::IpAddress host;
  REQUIRE(host.FromString(family == AF_INET ? "127.0.0.1" : "::1"));
  return {host, 0};
}

std::unique_ptr<base::UdpSocket> Open(base::Executor& executor, int family) {
  base::SocketOptions options;
  options.address_family = family;
  auto result = base::UdpSocket::Open(executor, options);
  REQUIRE(result.ok());
  REQUIRE_OK((*result)->Bind(Loopback(family)));
  return std::move(*result);
}

void CallbackRoundTrip(int family) {
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> sender, receiver;
  std::array<std::byte, 60000> bytes{};
  for (size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = std::byte(i % 251);
  }
  const std::array<size_t, 4> sizes{0, 1, 1200, 60000};
  size_t sent = 0, received = 0, closed = 0;
  std::function<void()> send_next;
  std::function<void()> advance;
  send_next = [&] {
    const size_t size = sizes[sent % sizes.size()];
    std::array<base::ConstBuffer, 2> buffers{
        base::ConstBuffer(bytes.data(), size / 2),
        base::ConstBuffer(bytes.data() + size / 2, size - size / 2)};
    base::Datagram packet{buffers, *receiver->LocalAddress()};
    REQUIRE_OK(sender->Send(packet, [&, size](base::DatagramSendResult result) {
      REQUIRE_OK(result.status);
      REQUIRE(result.bytes == size);
      ++sent;
      advance();
    }));
  };
  advance = [&] {
    if (sent != received) {
      return;
    }
    if (received != 1000) {
      send_next();
      return;
    }
    REQUIRE_OK(receiver->WaitClosed([&](base::Status result) {
      REQUIRE_OK(result);
      receiver.reset();
      if (++closed == 2) {
        executor.Stop();
      }
    }));
    REQUIRE_OK(sender->WaitClosed([&](base::Status result) {
      REQUIRE_OK(result);
      sender.reset();
      if (++closed == 2) {
        executor.Stop();
      }
    }));
    receiver->Close();
    sender->Close();
  };
  executor.Run([&] {
    sender = Open(executor, family);
    receiver = Open(executor, family);
    REQUIRE(sender->capabilities().send_buffer_size > 0);
    REQUIRE_OK(receiver->StartReceive(
        [&](base::ReceiveBatch batch) {
          REQUIRE(batch.size() == 1);
          const auto& packet = batch.packets()[0];
          const size_t size = sizes[received % sizes.size()];
          REQUIRE(packet.payload.size() == size);
          REQUIRE(!packet.payload_truncated);
          REQUIRE(std::memcmp(packet.payload.data(), bytes.data(), size) == 0);
          REQUIRE(packet.peer == *sender->LocalAddress());
          if (receiver->capabilities().receive_destination) {
            REQUIRE(packet.info.local_address ==
                    receiver->LocalAddress().value());
          }
          ++received;
          // Arrival does not establish that the sender callback has run.
          advance();
        },
        [](base::Status completion_status) { REQUIRE_OK(completion_status); }));
    send_next();
  });
  REQUIRE(sent == 1000 && received == 1000 && closed == 2);
}

void ClosePendingAndBackpressure() {
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> socket;
  size_t completed = 0;
  bool closed = false;
  executor.Run([&] {
    base::SocketOptions options;
    options.max_pending_send_batches = 2;
    auto opened = base::UdpSocket::Open(executor, options);
    REQUIRE(opened.ok());
    socket = std::move(*opened);
    REQUIRE_OK(socket->Bind(Loopback(AF_INET)));
    REQUIRE_OK(
        socket->StartReceive([](base::ReceiveBatch) {}, [](base::Status) {}));
    REQUIRE(base::IsFailedPrecondition(
        socket->StartReceive([](base::ReceiveBatch) {}, [](base::Status) {})));
    const base::Datagram packet{{}, *socket->LocalAddress()};
    for (int i = 0; i < 2; ++i) {
      REQUIRE_OK(socket->Send(packet, [&](base::DatagramSendResult result) {
        REQUIRE(result.status.ok() || base::IsCancelled(result.status));
        ++completed;
      }));
    }
    REQUIRE(base::IsResourceExhausted(socket->Send(
        packet, [](base::DatagramSendResult) { REQUIRE(false); })));
    REQUIRE_OK(socket->WaitClosed([&](base::Status completion_status) {
      REQUIRE_OK(completion_status);
      REQUIRE(completed == 2);
      REQUIRE(socket->closed());
      socket.reset();
      closed = true;
      executor.Stop();
    }));
    socket->Close();
    socket->Close();
    REQUIRE(base::IsFailedPrecondition(socket->Send(
        packet, [](base::DatagramSendResult) { REQUIRE(false); })));
  });
  REQUIRE(closed);
}

void SelectedEventLoop() {
  auto loop = NewLoop();
  auto socket = base::UdpSocketTestPeer::Open(*loop);
  REQUIRE_OK(socket->Bind(Loopback(AF_INET)));
  bool received = false, sent = false, closed = false;
  REQUIRE_OK(socket->StartReceive(
      [&](base::ReceiveBatch batch) {
        REQUIRE(batch.size() == 1 && batch.packets()[0].payload.empty());
        received = true;
      },
      [](base::Status result) { REQUIRE_OK(result); }));
  REQUIRE_OK(socket->Send({{}, *socket->LocalAddress()},
                          [&](base::DatagramSendResult result) {
                            REQUIRE_OK(result.status);
                            sent = true;
                          }));
  RunUntil(*loop, [&] { return received && sent; });
#if defined(__linux__) && defined(__x86_64__) && defined(__clang__) && \
    !defined(__ANDROID__) && defined(__cpp_rtti)
  // Simulate EAGAIN on an already writable descriptor. Each MOD must deliver
  // a fresh edge, even after the preceding notification was disarmed.
  for (int i = 0; i < 2; ++i) {
    base::UdpSocketTestPeer::BlockWriter(*socket);
    REQUIRE(base::UdpSocketTestPeer::WriteBlocked(*socket));
    RunUntil(*loop, [&] {
      return !base::UdpSocketTestPeer::WriteBlocked(*socket);
    });
  }
#endif
  // Let an overlapped receive become pending before closing it.
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE_OK(socket->WaitClosed([&](base::Status result) {
    REQUIRE_OK(result);
    socket.reset();
    closed = true;
  }));
  socket->Close();
  RunUntil(*loop, [&] { return closed; });
}

void CallbackExceptionDrains() {
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> socket;
  bool closed = false;
  executor.Run([&] {
    socket = Open(executor, AF_INET);
    REQUIRE_OK(socket->WaitClosed([&](base::Status result) {
      REQUIRE(base::IsInternal(result));
      REQUIRE(socket->closed());
      socket.reset();
      closed = true;
      executor.Stop();
    }));
    REQUIRE_OK(socket->StartReceive(
        [](base::ReceiveBatch) { throw std::runtime_error("receive failed"); },
        [](base::Status result) { REQUIRE_OK(result); }));
    REQUIRE_OK(socket->Send({{}, *socket->LocalAddress()},
                            [](base::DatagramSendResult) {}));
  });
  REQUIRE(closed);
}

void AddressAndOptions() {
  base::IpAddress host;
  REQUIRE(host.FromString("fe80::1234"));
  base::SocketAddress address(host, 12345, 17);
  const auto native = address.ToNative();
  const auto* pointer = reinterpret_cast<const sockaddr*>(&native);
  REQUIRE(
      base::SocketAddress::FromNative(pointer, address.native_size()).value() ==
      address);
  REQUIRE(!base::SocketAddress::FromNative(pointer, 1).ok());
  REQUIRE(!base::SocketAddress::FromNative(nullptr, 0).ok());
  base::Executor executor;
  REQUIRE(!base::UdpSocket::Open(executor).ok());
  executor.Run([&] {
    base::SocketOptions options;
    options.receive_budget = 0;
    REQUIRE(base::IsInvalidArgument(
        base::UdpSocket::Open(executor, options).status()));
    for (size_t count : {size_t{0}, size_t{17}, size_t{128}}) {
      options = {};
      options.max_receive_packet_size = 1472;
      options.receive_coalescing = base::SocketFeature::kDisabled;
      options.receive_batch_size = count;
      REQUIRE(base::IsInvalidArgument(
          base::UdpSocket::Open(executor, options).status()));
    }
    options = {};
    options.receive_budget = 64;
    options.send_segmentation = base::SocketFeature::kRequired;
    auto result = base::UdpSocket::Open(executor, options);
    if (!result.ok()) {
      REQUIRE(base::IsUnimplemented(result.status()));
      executor.Stop();
    } else {
      auto socket = std::move(*result);
      auto* pointer = socket.get();
      REQUIRE(socket->capabilities().send_segmentation);
      REQUIRE_OK(pointer->WaitClosed(
          [socket = std::move(socket), &executor](base::Status closed) {
            REQUIRE_OK(closed);
            executor.Stop();
          }));
      pointer->Close();
    }
  });
}

void BatchResults() {
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> socket;
  std::array<std::byte, 65535> bytes{};
  std::array<base::ConstBuffer, 3> buffers{
      base::ConstBuffer(bytes.data(), 17), base::ConstBuffer(bytes),
      base::ConstBuffer(bytes.data(), 123)};
  size_t received = 0;
  bool completed = false, empty_completed = false;
  auto finish = [&] {
    if (received != 2 || !completed || !empty_completed) {
      return;
    }
    REQUIRE_OK(socket->WaitClosed([&](base::Status result) {
      REQUIRE_OK(result);
      socket.reset();
      executor.Stop();
    }));
    socket->Close();
  };
  executor.Run([&] {
    socket = Open(executor, AF_INET);
    REQUIRE_OK(socket->StartReceive(
        [&](base::ReceiveBatch batch) {
          const auto payload = batch.packets()[0].payload;
          REQUIRE(payload.size() == (received ? 123 : 17));
          ++received;
          finish();
        },
        [](base::Status result) { REQUIRE_OK(result); }));
    std::array<base::Datagram, 3> packets;
    for (size_t i = 0; i < packets.size(); ++i) {
      packets[i] = {{&buffers[i], 1}, *socket->LocalAddress()};
    }
    const auto submitted =
        socket->SendBatch(packets, [&](base::SendBatchResult result) {
          REQUIRE(result.packets.size() == 3 && !result.status.ok());
          REQUIRE_OK(result.packets[0].status);
          REQUIRE(!result.packets[1]
                       .status.ok());  // Larger than the IPv4 UDP limit.
          REQUIRE_OK(result.packets[2].status);
          REQUIRE(result.packets[0].bytes == 17 &&
                  result.packets[2].bytes == 123);
#if defined(BASE_UDP_TEST_MMSG_LATE_FAILURE)
          REQUIRE(!socket->capabilities().native_batch_send);
#endif
          completed = true;
          finish();
        });
    REQUIRE_OK(submitted);
    REQUIRE_OK(socket->SendBatch({}, [&](base::SendBatchResult result) {
      REQUIRE_OK(result.status);
      REQUIRE(result.packets.empty());
      empty_completed = true;
      finish();
    }));
  });
  REQUIRE(completed && empty_completed && received == 2);
}

void BatchOffloadAndFallback(bool metadata = false, int family = AF_INET) {
#if defined(BASE_UDP_TEST_MMSG_LATE_FAILURE)
  constexpr bool verify_mmsg_fallback = true;
#else
  constexpr bool verify_mmsg_fallback = false;
#endif
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> socket;
  std::array<std::array<std::byte, 1200>, 16> bytes{};
  std::array<base::ConstBuffer, 16> buffers;
  std::array<bool, 16> seen{};
  size_t received = 0;
  bool sent = false;
  auto finish = [&] {
    if (!sent || received != bytes.size()) {
      return;
    }
    REQUIRE_OK(socket->WaitClosed([&](base::Status result) {
      REQUIRE_OK(result);
      socket.reset();
      executor.Stop();
    }));
    socket->Close();
  };
  executor.Run([&] {
    base::SocketOptions options;
    options.address_family = family;
    options.send_segmentation =
        metadata ? base::SocketFeature::kDisabled : base::SocketFeature::kAuto;
    options.receive_coalescing =
        metadata ? base::SocketFeature::kDisabled : base::SocketFeature::kAuto;
    options.receive_tos =
        metadata ? base::SocketFeature::kAuto : base::SocketFeature::kDisabled;
    auto opened = base::UdpSocket::Open(executor, options);
    REQUIRE(opened.ok());
    socket = std::move(*opened);
    REQUIRE_OK(socket->Bind(Loopback(family)));
    REQUIRE_OK(socket->StartReceive(
        [&](base::ReceiveBatch batch) {
          for (const auto& packet : batch.packets()) {
            const auto index = packet.payload.empty()
                                   ? size_t{0}
                                   : std::to_integer<size_t>(packet.payload[0]);
            REQUIRE(index < bytes.size() && !seen[index]);
            const size_t expected =
                metadata && index == 0 ? 0 : (index == 15 ? 17 : 1200);
            REQUIRE(packet.payload.size() == expected);
            if (metadata && socket->capabilities().receive_tos) {
              REQUIRE(packet.info.tos == index % 2);
            }
            seen[index] = true;
            ++received;
          }
          finish();
        },
        [](base::Status result) { REQUIRE_OK(result); }));
    std::array<base::Datagram, 16> packets;
    for (size_t i = 0; i < packets.size(); ++i) {
      bytes[i][0] = std::byte(i);
      buffers[i] = {bytes[i].data(),
                    metadata && i == 0 ? 0u : (i == 15 ? 17u : 1200u)};
      packets[i] = {{&buffers[i], 1}, *socket->LocalAddress()};
      if (metadata) {
        packets[i].source_address = socket->LocalAddress()->host();
        if (socket->capabilities().receive_tos) {
          packets[i].tos = uint8_t(i % 2);
        }
      }
    }
    REQUIRE_OK(socket->SendBatch(packets, [&](base::SendBatchResult result) {
      REQUIRE_OK(result.status);
      REQUIRE(result.packets.size() == bytes.size());
      if (verify_mmsg_fallback && metadata) {
        REQUIRE(!socket->capabilities().native_batch_send);
      }
      for (size_t i = 0; i < result.packets.size(); ++i) {
        REQUIRE_OK(result.packets[i].status);
        REQUIRE(result.packets[i].bytes ==
                (metadata && i == 0 ? 0 : (i == 15 ? 17 : 1200)));
      }
      sent = true;
      finish();
    }));
  });
  REQUIRE(received == bytes.size() && sent);
}

void SingleSendDescriptorsAndReuse() {
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> socket;
  std::array<std::byte, 64> bytes{};
  for (size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = std::byte(i);
  }
  constexpr std::array<size_t, 6> counts{0, 1, 2, 4, 5, 64};
  size_t iteration = 0;
  size_t expected = 0;
  size_t received = 0, expected_datagrams = 1;
  bool sent = false;
  std::function<void()> advance;
  auto send = [&] {
    sent = false;
    received = 0;
    const auto mode = (iteration / counts.size()) % 3;
    expected_datagrams = mode == 2 ? 2 : 1;
    expected = counts[iteration % counts.size()];
    std::array<base::ConstBuffer, 64> descriptors;
    for (size_t i = 0; i < expected; ++i) {
      descriptors[i] = {&bytes[i], 1};
    }
    base::Datagram packet{std::span(descriptors).first(expected),
                          *socket->LocalAddress()};
    if (mode == 1) {
      const auto result = socket->Send(packet);
      REQUIRE_OK(result.status);
      REQUIRE(result.bytes == expected);
      sent = true;
    } else if (mode == 2) {
      std::array<base::Datagram, 2> packets{packet, packet};
      REQUIRE_OK(socket->SendBatch(packets, [&](base::SendBatchResult result) {
        REQUIRE_OK(result.status);
        REQUIRE(result.packets.size() == 2);
        for (const auto& packet : result.packets) {
          REQUIRE_OK(packet.status);
          REQUIRE(packet.bytes == expected);
        }
        sent = true;
        advance();
      }));
      REQUIRE(!sent);
    } else {
      REQUIRE_OK(socket->Send(packet, [&](base::DatagramSendResult result) {
        REQUIRE_OK(result.status);
        REQUIRE(result.bytes == expected);
        sent = true;
        advance();
      }));
      REQUIRE(!sent);
    }
    // Accepted sends must preserve their descriptors, never borrow this array.
    descriptors.fill({});
  };
  advance = [&] {
    if (!sent || received != expected_datagrams) {
      return;
    }
    if (++iteration < 180) {
      send();
      return;
    }
    REQUIRE_OK(socket->WaitClosed([&](base::Status result) {
      REQUIRE_OK(result);
      socket.reset();
      executor.Stop();
    }));
    socket->Close();
  };
  executor.Run([&] {
    socket = Open(executor, AF_INET);
    REQUIRE_OK(socket->StartReceive(
        [&](base::ReceiveBatch batch) {
          REQUIRE(batch.size() == 1);
          const auto payload = batch.packets()[0].payload;
          REQUIRE(payload.size() == expected);
          REQUIRE(std::equal(payload.begin(), payload.end(), bytes.begin()));
          ++received;
          advance();
        },
        [](base::Status result) { REQUIRE_OK(result); }));
    send();
  });
  REQUIRE(iteration == 180);
}

void ReceiveBudgetDrainsBurst() {
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> socket;
  std::array<std::byte, 70> bytes{};
  std::array<bool, 70> seen{};
  size_t sent = 0, received = 0;
  auto finish = [&] {
    if (sent != bytes.size() || received != bytes.size()) {
      return;
    }
    REQUIRE_OK(socket->WaitClosed([&](base::Status result) {
      REQUIRE_OK(result);
      socket.reset();
      executor.Stop();
    }));
    socket->Close();
  };
  executor.Run([&] {
    base::SocketOptions options;
    options.receive_budget = 1;
    auto opened = base::UdpSocket::Open(executor, options);
    REQUIRE(opened.ok());
    socket = std::move(*opened);
    REQUIRE_OK(socket->Bind(Loopback(AF_INET)));
    REQUIRE_OK(socket->StartReceive(
        [&](base::ReceiveBatch batch) {
          for (const auto& packet : batch.packets()) {
            REQUIRE(packet.payload.size() == 1);
            const auto index = std::to_integer<size_t>(packet.payload[0]);
            REQUIRE(index < seen.size() && !seen[index]);
            seen[index] = true;
            ++received;
          }
          finish();
        },
        [](base::Status result) { REQUIRE_OK(result); }));
    for (size_t i = 0; i < bytes.size(); ++i) {
      bytes[i] = std::byte(i);
      base::ConstBuffer buffer{&bytes[i], 1};
      REQUIRE_OK(socket->Send({{&buffer, 1}, *socket->LocalAddress()},
                              [&](base::DatagramSendResult result) {
                                REQUIRE_OK(result.status);
                                ++sent;
                                finish();
                              }));
    }
  });
  REQUIRE(sent == bytes.size() && received == bytes.size());
}

void ReceiveSlots(int family, size_t batch_size, bool metadata = true) {
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> socket;
  std::array<std::array<std::byte, 1800>, 64> bytes{};
  std::array<bool, 64> seen{};
  size_t sent = 0, received = 0;
  const auto size_for = [](size_t i) -> size_t {
    if (!i) {
      return 0;
    }
    constexpr size_t sizes[] = {1, 1200, 1472, 1800};
    return sizes[i % 4];
  };
  auto finish = [&] {
    if (sent != bytes.size() || received != bytes.size()) {
      return;
    }
#if defined(BASE_UDP_TEST_MMSG_LATE_FAILURE)
    REQUIRE(!socket->capabilities().native_batch_receive);
#endif
    REQUIRE_OK(socket->WaitClosed([&](base::Status result) {
      REQUIRE_OK(result);
      socket.reset();
      executor.Stop();
    }));
    socket->Close();
  };
  executor.Run([&] {
    base::SocketOptions options;
    options.address_family = family;
    options.receive_budget = 1;
    options.max_receive_packet_size = 1472;
    options.receive_batch_size = batch_size;
    if (batch_size == 1) {
      options.native_completion = base::SocketFeature::kDisabled;
    }
    options.receive_tos = metadata ? base::SocketFeature::kAuto : base::SocketFeature::kDisabled;
    options.receive_destination = metadata ? base::SocketFeature::kAuto : base::SocketFeature::kDisabled;
    auto opened = base::UdpSocket::Open(executor, options);
    REQUIRE(opened.ok());
    socket = std::move(*opened);
    REQUIRE_OK(socket->Bind(Loopback(family)));
    const auto caps = socket->capabilities();
    REQUIRE(!caps.receive_timestamp);
    if (batch_size == 1) {
      REQUIRE(!caps.native_batch_receive);
    }
#if defined(BASE_UDP_TEST_MMSG_UNAVAILABLE)
    REQUIRE(!caps.native_batch_receive);
    REQUIRE(!caps.native_batch_send);
#elif defined(BASE_UDP_TEST_MMSG_LATE_FAILURE)
    REQUIRE(caps.native_batch_receive == (batch_size > 1));
    REQUIRE(caps.native_batch_send);
#endif
    REQUIRE_OK(socket->StartReceive(
        [&, caps](base::ReceiveBatch batch) {
          REQUIRE(batch.size() <= batch_size);
          for (const auto& packet : batch.packets()) {
            REQUIRE(!packet.info.kernel_receive_time);
            REQUIRE(packet.info.dispatch_time != base::Timestamp::Zero());
            REQUIRE(packet.info.dispatch_time ==
                    batch.packets().front().info.dispatch_time);
            const size_t index =
                packet.payload.empty()
                    ? 0
                    : std::to_integer<size_t>(packet.payload[0]);
            REQUIRE(index < seen.size() && !seen[index]);
            seen[index] = true;
            const auto size = size_for(index);
            REQUIRE(packet.payload.size() == std::min(size, size_t(1472)));
            REQUIRE(packet.payload_truncated == (size > 1472));
            REQUIRE(!packet.control_truncated);
            REQUIRE(packet.peer == *socket->LocalAddress());
            if (metadata) {
              REQUIRE(packet.info.local_address == socket->LocalAddress().value());
            } else {
              REQUIRE(packet.info.local_address == socket->LocalAddress().value());
              REQUIRE(!packet.info.tos);
            }
            if (caps.receive_tos)
              REQUIRE(packet.info.tos.has_value());
            if (packet.original_payload_size)
              REQUIRE(*packet.original_payload_size == size);
            REQUIRE(std::equal(packet.payload.begin(), packet.payload.end(),
                               bytes[index].begin()));
            ++received;
          }
          finish();
        },
        [](base::Status result) { REQUIRE_OK(result); }));
    for (size_t i = 0; i < bytes.size(); ++i) {
      bytes[i].fill(std::byte(i));
      base::ConstBuffer buffer(bytes[i].data(), size_for(i));
      REQUIRE_OK(socket->Send({{&buffer, 1}, *socket->LocalAddress()},
                              [&](base::DatagramSendResult result) {
                                REQUIRE_OK(result.status);
                                ++sent;
                                finish();
                              }));
    }
  });
  REQUIRE(received == bytes.size());
}

void ReceiveMetadata(int family) {
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> socket;
  bool received = false;
  bool sent = false;
  auto finish = [&] {
    if (!received || !sent) {
      return;
    }
    REQUIRE_OK(socket->WaitClosed([&](base::Status result) {
      REQUIRE_OK(result);
      socket.reset();
      executor.Stop();
    }));
    socket->Close();
  };
  executor.Run([&] {
    base::SocketOptions options;
    options.address_family = family;
    options.receive_tos = base::SocketFeature::kAuto;
    options.receive_hop_limit = base::SocketFeature::kAuto;
    options.receive_timestamp = base::SocketFeature::kAuto;
    auto opened = base::UdpSocket::Open(executor, options);
    REQUIRE(opened.ok());
    socket = std::move(*opened);
    REQUIRE_OK(socket->Bind(
        {family == AF_INET ? base::IpAddress::Any4() : base::IpAddress::Any6(),
         0}));
    const auto target = base::SocketAddress(Loopback(family).host(),
                                            socket->LocalAddress()->port());
    const auto caps = socket->capabilities();
    REQUIRE_OK(socket->StartReceive(
        [&, target, caps](base::ReceiveBatch batch) {
          const auto& info = batch.packets()[0].info;
          if (caps.receive_destination) {
            REQUIRE(info.local_address == target);
          }
          if (caps.receive_tos) {
            REQUIRE(info.tos.has_value());
          }
          if (caps.receive_hop_limit) {
            REQUIRE(info.hop_limit && *info.hop_limit > 0);
          }
          if (caps.receive_timestamp) {
            REQUIRE(info.kernel_receive_time.has_value());
          }
          REQUIRE(info.dispatch_time.IsInitialized());
          received = true;
          finish();
        },
        [](base::Status result) { REQUIRE_OK(result); }));
    REQUIRE_OK(socket->Send({{}, target}, [&](base::DatagramSendResult result) {
      REQUIRE_OK(result.status);
      sent = true;
      finish();
    }));
  });
  REQUIRE(received);
}

#if BASE_ENABLE_COROUTINES
void CoroutineReceiveSlots(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    base::SocketOptions options;
    options.max_receive_packet_size = 1472;
    auto opened = base::UdpSocket::Open(executor, options);
    REQUIRE(opened.ok());
    auto socket = std::move(*opened);
    REQUIRE_OK(socket->Bind(Loopback(AF_INET)));
    co_await coro::try_([&]() -> coro::Task<void> {
      std::array<std::byte, 16> bytes{};
      std::array<base::ConstBuffer, 16> buffers;
      std::array<base::Datagram, 16> packets;
      for (size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = std::byte(i);
        buffers[i] = {&bytes[i], 1};
        packets[i] = {{&buffers[i], 1}, *socket->LocalAddress()};
      }
      auto sent = co_await socket->async_send_batch(packets);
      REQUIRE_OK(sent.status);
      REQUIRE(sent.packets.size() == packets.size());
      uint32_t seen = 0;
      size_t count = 0;
      while (count < bytes.size()) {
        auto batch = co_await socket->async_receive_batch();
        REQUIRE(batch.ok() && !batch->empty());
        const auto first = batch->packets()[0].payload[0];
        co_await executor.Yield();
        REQUIRE(batch->packets()[0].payload[0] == first);
        for (const auto& packet : batch->packets()) {
          REQUIRE(packet.payload.size() == 1);
          const auto index = std::to_integer<size_t>(packet.payload[0]);
          REQUIRE(index < 16 && !(seen & (uint32_t{1} << index)));
          seen |= uint32_t{1} << index;
          ++count;
        }
      }
      auto single_batch = co_await socket->async_send_batch(
          std::span<const base::Datagram>(packets).first(1));
      REQUIRE_OK(single_batch.status);
      REQUIRE(single_batch.packets.size() == 1 &&
              single_batch.packets[0].bytes == 1);
      REQUIRE((co_await socket->async_receive_batch()).ok());
      done = true;
    }).finally([&]() -> coro::Task<void> {
      REQUIRE_OK(co_await socket->async_close());
    });
    executor.Stop();
  });
  REQUIRE(done);
}

void CoroutineOperations(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  size_t completed = 0, observed_at = 0;
  bool serviced = false;
  executor.Run([&]() -> coro::Task<void> {
    base::SocketOptions options;
    options.receive_budget = 2;
    auto opened = base::UdpSocket::Open(executor, options);
    REQUIRE(opened.ok());
    auto socket = std::move(*opened);
    REQUIRE_OK(socket->Bind(Loopback(AF_INET)));
    co_await coro::try_([&]() -> coro::Task<void> {
      std::array<std::byte, 1200> bytes{};
      base::ConstBuffer buffer(bytes);
      const base::Datagram packet{{&buffer, 1}, *socket->LocalAddress()};
      auto rejected =
          co_await socket->async_send({{&buffer, 1}, Loopback(AF_INET6)});
      REQUIRE(base::IsInvalidArgument(rejected.status));
      REQUIRE(rejected.bytes == 0 && rejected.native_error == 0);
      for (int i = 0; i < 1000; ++i) {
        auto pending = socket->async_send(packet);
        auto moved = std::move(pending);
        auto sent = co_await moved;
        REQUIRE_OK(sent.status);
        REQUIRE(sent.bytes == bytes.size() && sent.native_error == 0);
        auto received = co_await socket->async_receive_batch();
        REQUIRE(received.ok() && received->size() == 1);
        REQUIRE(received->packets()[0].payload.size() == bytes.size());
        if (++completed == 1) {
          executor.event_loop()
              .PostTask([&] {
                serviced = true;
                observed_at = completed;
              })
              .Detach();
        }
      }
      REQUIRE(serviced && observed_at < completed);
      // A cancellation must retire a native receive before a new wait starts.
      auto result = co_await coro::anyOf(
          socket->async_receive_batch(),
          executor.WaitFor(base::TimeDelta::FromMilliseconds(2)));
      REQUIRE(!std::get<0>(result));
      auto sent = co_await socket->async_send(packet);
      REQUIRE_OK(sent.status);
      // Only the final awaiter address may be registered after cancellation.
      auto next = socket->async_receive_batch();
      auto moved = std::move(next);
      auto received = co_await moved;
      REQUIRE(received.ok() && received->size() == 1);
      REQUIRE(received->packets()[0].payload.size() == bytes.size());
      // anyOf must retire the losing native send before its borrowed payload
      // leaves this block. A send that already succeeded still reaches us.
      auto race =
          co_await coro::anyOf(socket->async_send(packet), executor.Yield());
      if (std::get<0>(race)) {
        REQUIRE_OK(std::get<0>(race)->status);
        REQUIRE(std::get<0>(race)->bytes == bytes.size());
      }
    }).finally([&]() -> coro::Task<void> {
      REQUIRE_OK(co_await socket->async_close());
    });
    REQUIRE(socket->closed());
    socket.reset();
    done = true;
    executor.Stop();
  });
  REQUIRE(done);
}

void CancellationClosesSocket(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool cleaned = false;
  executor.Run([&]() -> coro::Task<void> {
    co_await coro::anyOf(
        [&]() -> coro::Task<void> {
          auto socket = Open(executor, AF_INET);
          co_await coro::try_([&]() -> coro::Task<void> {
            co_await socket->async_receive_batch();
            REQUIRE(false);
          }).finally([&]() -> coro::Task<void> {
            REQUIRE_OK(co_await socket->async_close());
            cleaned = socket->closed();
          });
        },
        executor.WaitFor(base::TimeDelta::FromMilliseconds(2)));
    REQUIRE(cleaned);
    executor.Stop();
  });
  REQUIRE(cleaned);
}

void ExecutorShutdownDrains(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool cleaned = false;
  executor.Run([&]() -> coro::Task<void> {
    auto socket = Open(executor, AF_INET);
    executor.event_loop()
        .PostDelayedTask([&] { executor.Shutdown(); },
                         base::TimeDelta::FromMilliseconds(2))
        .Detach();
    co_await coro::try_([&]() -> coro::Task<void> {
      auto result = co_await socket->async_receive_batch();
      (void)result;
      REQUIRE(false);
    }).finally([&]() -> coro::Task<void> {
      REQUIRE_OK(co_await socket->async_close());
      cleaned = true;
    });
  });
  REQUIRE(cleaned);
}

void MixedOperations(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    auto socket = Open(executor, AF_INET);
    co_await coro::try_([&]() -> coro::Task<void> {
      bool received = false;
      REQUIRE_OK(socket->StartReceive(
          [&](base::ReceiveBatch batch) {
            REQUIRE(batch.size() == 1 && batch.packets()[0].payload.empty());
            socket->StopReceive();
            received = true;
          },
          [](base::Status result) { REQUIRE_OK(result); }));
      REQUIRE(base::IsFailedPrecondition(
          (co_await socket->async_receive_batch()).status()));
      REQUIRE_OK(
          (co_await socket->async_send({{}, *socket->LocalAddress()})).status);
      while (!received) {
        co_await executor.Yield();
      }
      REQUIRE_OK(socket->Send(
          {{}, *socket->LocalAddress()},
          [](base::DatagramSendResult result) { REQUIRE_OK(result.status); }));
      REQUIRE((co_await socket->async_receive_batch()).ok());
      done = true;
    }).finally([&]() -> coro::Task<void> {
      REQUIRE_OK(co_await socket->async_close());
    });
    executor.Stop();
  });
  REQUIRE(done);
}
#endif

void ChainedSendIsDeferredAndFair() {
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> sender, receiver;
  const std::array<std::byte, 1> bytes{};
  const base::ConstBuffer view(bytes.data(), bytes.size());
  base::Datagram packet{{&view, 1}, {}};
  size_t sent = 0;
  size_t closed = 0;
  bool initiating = false;
  bool observer_ran = false;
  std::function<void()> submit;
  submit = [&] {
    initiating = true;
    REQUIRE_OK(sender->Send(packet, [&](base::DatagramSendResult result) {
      REQUIRE(!initiating);
      REQUIRE_OK(result.status);
      REQUIRE(result.bytes == bytes.size());
      if (++sent < 512) {
        submit();
        return;
      }
      REQUIRE_OK(sender->WaitClosed([&](base::Status close_status) {
        REQUIRE_OK(close_status);
        sender.reset();
        if (++closed == 2) {
          executor.Stop();
        }
      }));
      REQUIRE_OK(receiver->WaitClosed([&](base::Status close_status) {
        REQUIRE_OK(close_status);
        receiver.reset();
        if (++closed == 2) {
          executor.Stop();
        }
      }));
      sender->Close();
      receiver->Close();
    }));
    initiating = false;
  };
  executor.Run([&] {
    sender = Open(executor, AF_INET);
    receiver = Open(executor, AF_INET);
    packet.peer = *receiver->LocalAddress();
    submit();
    executor.Post([&] {
      // A continuing completion chain must yield to already-posted work.
      REQUIRE(sent < 512);
      observer_ran = true;
    });
  });
  REQUIRE(sent == 512 && closed == 2 && observer_ran);
}

}  // namespace

int main() {
  std::cout << "Chained send fairness" << std::endl;
  ChainedSendIsDeferredAndFair();
  std::cout << "IPv4 roundtrip" << std::endl;
  CallbackRoundTrip(AF_INET);
  std::cout << "IPv6 roundtrip" << std::endl;
  CallbackRoundTrip(AF_INET6);
  std::cout << "Close and backpressure" << std::endl;
  ClosePendingAndBackpressure();
  std::cout << "Selected backend" << std::endl;
  SelectedEventLoop();
  std::cout << "Callback exception" << std::endl;
  CallbackExceptionDrains();
  std::cout << "Address and options" << std::endl;
  AddressAndOptions();
  std::cout << "Batch results" << std::endl;
  BatchResults();
  std::cout << "Batch offload/fallback" << std::endl;
  BatchOffloadAndFallback();
#ifndef _WIN32
  // POSIX mmsg ancillary grouping; Windows does not use this implementation.
  BatchOffloadAndFallback(true, AF_INET);
  BatchOffloadAndFallback(true, AF_INET6);
#endif
  std::cout << "Single-send descriptors and reuse" << std::endl;
  SingleSendDescriptorsAndReuse();
  std::cout << "Receive budget drains burst" << std::endl;
  ReceiveBudgetDrainsBurst();
  std::cout << "Receive slots and truncation" << std::endl;
  ReceiveSlots(AF_INET, 16);
  ReceiveSlots(AF_INET6, 16);
  ReceiveSlots(AF_INET, 1);
  ReceiveSlots(AF_INET, 1, false);
  ReceiveSlots(AF_INET6, 1, false);
  std::cout << "Receive metadata" << std::endl;
  ReceiveMetadata(AF_INET);
  ReceiveMetadata(AF_INET6);
#if BASE_ENABLE_COROUTINES
  for (auto mode : {base::CoroutineResumeMode::kCorralFifo,
                    base::CoroutineResumeMode::kBaseChained}) {
    std::cout << "Coroutine receive slots" << std::endl;
    CoroutineReceiveSlots(mode);
    std::cout << "Coroutine operations" << std::endl;
    CoroutineOperations(mode);
    std::cout << "Coroutine cancellation" << std::endl;
    CancellationClosesSocket(mode);
    std::cout << "Executor shutdown" << std::endl;
    ExecutorShutdownDrains(mode);
    std::cout << "Mixed operations" << std::endl;
    MixedOperations(mode);
  }
#endif
  std::cout << "UDP socket tests passed\n";
}
