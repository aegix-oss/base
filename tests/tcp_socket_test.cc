#include "base/network/tcp_socket.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <vector>

#include "base/executor.h"
#include "base/tests/test_support.h"

#if BASE_ENABLE_COROUTINES
#include "base/coroutine/coroutine.h"

namespace coro = base::coro;
#endif

namespace base {
class TcpSocketTestPeer {
 public:
  static std::unique_ptr<TcpSocket> Open(EventLoop& loop,
                                         SocketOptions options) {
    auto socket = std::unique_ptr<TcpSocket>(new TcpSocket(loop, options));
    REQUIRE_OK(socket->Initialize());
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

struct Pair {
  TestLoopPtr loop = NewLoop();
  std::unique_ptr<base::TcpSocket> listener, client, server;

  void Open(int family, bool readiness = false) {
    base::SocketOptions options;
    options.address_family = family;
    options.send_buffer_size = options.receive_buffer_size = 4096;
    options.max_pending_send_batches = 1;
    options.max_pending_send_bytes = 2 * 1024 * 1024;
    if (readiness) {
      options.native_completion = base::SocketFeature::kDisabled;
    }
    listener = base::TcpSocketTestPeer::Open(*loop, options);
    client = base::TcpSocketTestPeer::Open(*loop, options);
    base::Socket& common = *listener;
    REQUIRE_OK(common.Bind(Loopback(family)));
    REQUIRE_OK(listener->Listen());
    bool connected = false;
    REQUIRE_OK(listener->Accept([&](base::TcpSocket::AcceptResult result) {
      REQUIRE(result.ok());
      server = std::move(*result);
    }));
    REQUIRE_OK(client->Connect(*listener->LocalAddress(),
                               [&](base::Status completion_status) {
                                 REQUIRE_OK(completion_status);
                                 connected = true;
                               }));
    REQUIRE(!connected && !server);
    RunUntil(*loop, [&] { return connected && server; });
    REQUIRE(*client->PeerAddress() == *listener->LocalAddress());
    REQUIRE(*server->PeerAddress() == *client->LocalAddress());
    REQUIRE(*server->LocalAddress() == *listener->LocalAddress());
  }

  void Close(bool server_error = false) {
    size_t closed = 0;
    for (auto* socket : {listener.get(), client.get(), server.get()}) {
      REQUIRE_OK(
          socket->WaitClosed([&, socket](base::Status completion_status) {
            if (server_error && socket == server.get()) {
              REQUIRE(!completion_status.ok());
            } else {
              REQUIRE_OK(completion_status);
            }
            REQUIRE(socket->closed());
            ++closed;
          }));
      base::Socket& common = *socket;
      common.Close();
    }
    RunUntil(*loop, [&] { return closed == 3; });
  }
};

void StreamAndHalfClose(int family, bool readiness) {
  Pair pair;
  pair.Open(family, readiness);
  std::vector<std::byte> payload(256 * 1024);
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = std::byte(i % 251);
  }
  std::array<std::byte, 3> reply{std::byte{1}, std::byte{2}, std::byte{3}};
  size_t received = 0, replied = 0;
  bool sent = false, server_eof = false, client_eof = false;
  bool in_send = false;
  REQUIRE_OK(pair.server->StartReceive(
      [&](base::ConstBuffer bytes) {
        if (bytes.empty()) {
          REQUIRE(received == payload.size() && !server_eof);
          server_eof = true;
          REQUIRE_OK(
              pair.server->Send(reply, [&](base::SocketTransferResult result) {
                REQUIRE_OK(result.status);
                REQUIRE(result.bytes == reply.size());
                REQUIRE_OK(pair.server->ShutdownWrite());
              }));
        } else {
          REQUIRE(received + bytes.size() <= payload.size());
          REQUIRE(!std::memcmp(bytes.data(), payload.data() + received,
                               bytes.size()));
          received += bytes.size();
        }
      },
      [](base::Status completion_status) { REQUIRE_OK(completion_status); }));
  REQUIRE_OK(pair.client->StartReceive(
      [&](base::ConstBuffer bytes) {
        if (bytes.empty()) {
          REQUIRE(replied == reply.size());
          client_eof = true;
        } else {
          REQUIRE(replied + bytes.size() <= reply.size());
          REQUIRE(
              !std::memcmp(bytes.data(), reply.data() + replied, bytes.size()));
          replied += bytes.size();
        }
      },
      [](base::Status completion_status) { REQUIRE_OK(completion_status); }));
  in_send = true;
  REQUIRE_OK(pair.client->Send(payload, [&](base::SocketTransferResult result) {
    REQUIRE(!in_send);
    REQUIRE_OK(result.status);
    REQUIRE(result.bytes == payload.size());
    sent = true;
    REQUIRE_OK(pair.client->ShutdownWrite());
    REQUIRE(base::IsFailedPrecondition(pair.client->Send({}, [](auto) {})));
  }));
  in_send = false;
  REQUIRE(base::IsResourceExhausted(pair.client->Send(reply, [](auto) {})));
  REQUIRE(base::IsFailedPrecondition(pair.client->ShutdownWrite()));
  RunUntil(*pair.loop, [&] { return sent && server_eof && client_eof; });
  bool eof_again = false;
  REQUIRE_OK(pair.server->Receive([&](base::TcpSocket::ReceiveResult result) {
    REQUIRE(result.ok() && result->empty());
    eof_again = true;
  }));
  REQUIRE(!eof_again);
  RunUntil(*pair.loop, [&] { return eof_again; });
  pair.Close();
}

void ClosePending(bool readiness) {
  Pair pair;
  pair.Open(AF_INET, readiness);
  std::vector<std::byte> bytes(1024 * 1024);
  bool read = false, write = false, accept = false;
  REQUIRE_OK(pair.server->Receive([&](base::TcpSocket::ReceiveResult result) {
    REQUIRE(!result.ok() && base::IsCancelled(result.status()));
    read = true;
  }));
  REQUIRE_OK(pair.listener->Accept([&](base::TcpSocket::AcceptResult result) {
    REQUIRE(!result.ok() && base::IsCancelled(result.status()));
    accept = true;
  }));
  REQUIRE_OK(pair.client->Send(bytes, [&](base::SocketTransferResult result) {
    REQUIRE(result.bytes <= bytes.size());
    REQUIRE(result.status.ok() || base::IsCancelled(result.status) ||
            result.native_error);
    write = true;
  }));
  pair.Close();
  REQUIRE(read && write && accept);
}

void RejectionAndRefusal() {
  auto loop = NewLoop();
  auto bound = base::TcpSocketTestPeer::Open(*loop, {});
  auto client = base::TcpSocketTestPeer::Open(*loop, {});
  REQUIRE_OK(bound->Bind(Loopback(AF_INET)));
  REQUIRE(!client->Send({}, [](auto) {}).ok());
  REQUIRE(!client->Receive([](auto) {}).ok());
  REQUIRE(!client->Accept([](auto) {}).ok());
  REQUIRE(!client->Listen().ok());
  REQUIRE(!client->Connect(*bound->LocalAddress(), {}).ok());
  auto destination = *bound->LocalAddress();
#ifdef __APPLE__
  // This host drops SYNs to inactive ports (also verified with raw sockets).
  // A TCP broadcast destination deterministically exercises native failure.
  base::IpAddress broadcast;
  REQUIRE(broadcast.FromString("255.255.255.255"));
  destination = {broadcast, 12345};
#endif
  bool failed = false;
  REQUIRE_OK(client->Connect(destination, [&](base::Status completion_status) {
    REQUIRE(!completion_status.ok());
    failed = true;
  }));
  RunUntil(*loop, [&] { return failed && client->closed(); });
  bool closed = false;
  REQUIRE_OK(bound->WaitClosed([&](base::Status completion_status) {
    REQUIRE_OK(completion_status);
    closed = true;
  }));
  bound->Close();
  RunUntil(*loop, [&] { return closed; });
}

void CloseConnecting() {
  auto loop = NewLoop();
  auto bound = base::TcpSocketTestPeer::Open(*loop, {});
  auto client = base::TcpSocketTestPeer::Open(*loop, {});
  REQUIRE_OK(bound->Bind(Loopback(AF_INET)));
  bool completed = false;
  REQUIRE_OK(client->Connect(*bound->LocalAddress(), [&](base::Status result) {
    REQUIRE(!result.ok());
    completed = true;
  }));
  client->Close();
  bound->Close();
  RunUntil(*loop,
           [&] { return completed && client->closed() && bound->closed(); });
}

void CallbackException() {
  Pair pair;
  pair.Open(AF_INET);
  std::array<std::byte, 1> bytes{};
  REQUIRE_OK(pair.server->StartReceive(
      [](base::ConstBuffer) {
        throw std::runtime_error("TCP receive callback");
      },
      [](base::Status) {}));
  bool sent = false;
  REQUIRE_OK(pair.client->Send(bytes, [&](auto result) {
    REQUIRE_OK(result.status);
    sent = true;
  }));
  RunUntil(*pair.loop, [&] { return sent && pair.server->closed(); });
  pair.Close(true);
}

struct EchoConnection {
  std::unique_ptr<base::TcpSocket> client, server;
  std::array<std::byte, 1200> payload{};
  size_t rounds = 0, offset = 0;
  bool client_eof = false, server_eof = false;

  void SendClient() {
    offset = 0;
    REQUIRE_OK(client->Send(payload, [this](base::SocketTransferResult result) {
      REQUIRE_OK(result.status);
      REQUIRE(result.bytes == payload.size());
      ReadClient();
    }));
  }

  void ReadClient() {
    REQUIRE_OK(client->Receive([this](base::TcpSocket::ReceiveResult result) {
      REQUIRE(result.ok());
      if (result->empty()) {
        REQUIRE(rounds == 32);
        client_eof = true;
        return;
      }
      REQUIRE(offset + result->size() <= payload.size());
      REQUIRE(!std::memcmp(result->data(), payload.data() + offset,
                           result->size()));
      offset += result->size();
      if (offset != payload.size()) {
        ReadClient();
      } else if (++rounds != 32) {
        SendClient();
      } else {
        REQUIRE_OK(client->ShutdownWrite());
        ReadClient();
      }
    }));
  }

  void ReadServer() {
    REQUIRE_OK(server->Receive([this](base::TcpSocket::ReceiveResult result) {
      REQUIRE(result.ok());
      if (result->empty()) {
        REQUIRE_OK(server->ShutdownWrite());
        server_eof = true;
        return;
      }
      REQUIRE_OK(server->Send(*result, [this](base::SocketTransferResult sent) {
        REQUIRE_OK(sent.status);
        ReadServer();
      }));
    }));
  }
};

void ConcurrentConnections() {
  auto loop = NewLoop();
  auto listener = base::TcpSocketTestPeer::Open(*loop, {});
  REQUIRE_OK(listener->Bind(Loopback(AF_INET)));
  REQUIRE_OK(listener->Listen());
  std::array<EchoConnection, 16> connections;
  size_t accepted = 0;
  std::function<void()> accept;
  accept = [&] {
    REQUIRE_OK(listener->Accept([&](base::TcpSocket::AcceptResult result) {
      REQUIRE(result.ok());
      auto& connection = connections[accepted++];
      connection.server = std::move(*result);
      connection.ReadServer();
      if (accepted != connections.size()) {
        accept();
      }
    }));
  };
  accept();
  for (size_t i = 0; i < connections.size(); ++i) {
    auto& connection = connections[i];
    connection.payload.fill(std::byte(i));
    connection.client = base::TcpSocketTestPeer::Open(*loop, {});
    REQUIRE_OK(connection.client->Connect(*listener->LocalAddress(),
                                          [&connection](base::Status result) {
                                            REQUIRE_OK(result);
                                            connection.SendClient();
                                          }));
  }
  RunUntil(*loop, [&] {
    return std::all_of(connections.begin(), connections.end(),
                       [](const auto& connection) {
                         return connection.client_eof && connection.server_eof;
                       });
  });
  size_t closed = 0;
  auto close = [&](base::Socket& socket) {
    REQUIRE_OK(socket.WaitClosed([&](base::Status result) {
      REQUIRE_OK(result);
      ++closed;
    }));
    socket.Close();
  };
  for (auto& connection : connections) {
    close(*connection.client);
    close(*connection.server);
  }
  close(*listener);
  RunUntil(*loop, [&] { return closed == 2 * connections.size() + 1; });
}

#if BASE_ENABLE_COROUTINES
void CoroutineOperations(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    base::SocketOptions options;
    options.receive_buffer_size = options.send_buffer_size = 4096;
    auto opened = base::TcpSocket::Open(executor, options);
    REQUIRE(opened.ok());
    auto listener = std::move(*opened);
    std::unique_ptr<base::TcpSocket> client, server;
    co_await coro::try_([&]() -> coro::Task<void> {
      REQUIRE_OK(listener->Bind(Loopback(AF_INET)));
      REQUIRE_OK(listener->Listen());
      auto cancelled = co_await coro::anyOf(
          listener->async_accept(),
          executor.WaitFor(base::TimeDelta::FromMilliseconds(2)));
      REQUIRE(!std::get<0>(cancelled));
      auto made = base::TcpSocket::Open(executor, options);
      REQUIRE(made.ok());
      client = std::move(*made);
      co_await coro::allOf(
          [&]() -> coro::Task<void> {
            REQUIRE_OK(
                co_await client->async_connect(*listener->LocalAddress()));
          },
          [&]() -> coro::Task<void> {
            auto accepted = co_await listener->async_accept();
            REQUIRE(accepted.ok());
            server = std::move(*accepted);
          });
      auto no_data = co_await coro::anyOf(
          server->async_receive(),
          executor.WaitFor(base::TimeDelta::FromMilliseconds(2)));
      REQUIRE(!std::get<0>(no_data));
      std::array<std::byte, 1291> payload{};
      for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = std::byte(i % 251);
      }
      for (size_t round = 0; round < 64; ++round) {
        auto sent = co_await client->async_send(payload);
        REQUIRE_OK(sent.status);
        REQUIRE(sent.bytes == payload.size());
        size_t count = 0;
        while (count < payload.size()) {
          auto received = co_await server->async_receive();
          REQUIRE(received.ok() && !received->empty());
          co_await executor.Yield();
          REQUIRE(count + received->size() <= payload.size());
          REQUIRE(!std::memcmp(received->data(), payload.data() + count,
                               received->size()));
          count += received->size();
        }
      }
      // Force backpressure while the receiver is idle. Cancellation must retire
      // the borrowed payload and native OVERLAPPED before anyOf returns.
      std::vector<std::byte> large(2 * 1024 * 1024, std::byte{42});
      auto interrupted = co_await coro::anyOf(
          client->async_send(large),
          executor.WaitFor(base::TimeDelta::FromMilliseconds(2)));
      REQUIRE(std::get<1>(interrupted));
      const auto& sent_prefix = std::get<0>(interrupted);
      if (sent_prefix) {
        REQUIRE(sent_prefix->bytes < large.size());
      }
      REQUIRE_OK(client->ShutdownWrite());
      size_t drained = 0;
      for (;;) {
        auto received = co_await server->async_receive();
        REQUIRE(received.ok());
        if (received->empty()) {
          break;
        }
        drained += received->size();
        REQUIRE(drained <= large.size());
        for (auto byte : *received) {
          REQUIRE(byte == std::byte{42});
        }
      }
      // Native cancellation may have transmitted bytes beyond the confirmed
      // completion prefix. It is not a transactional rollback of the stream.
      if (sent_prefix) {
        REQUIRE(drained >= sent_prefix->bytes);
      }
      done = true;
    }).finally([&]() -> coro::Task<void> {
      if (server) {
        REQUIRE_OK(co_await server->async_close());
      }
      if (client) {
        REQUIRE_OK(co_await client->async_close());
      }
      REQUIRE_OK(co_await listener->async_close());
    });
    executor.Stop();
  });
  REQUIRE(done);
}

void ShutdownCancelsAccept(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool drained = false;
  executor.Run([&]() -> coro::Task<void> {
    auto opened = base::TcpSocket::Open(executor);
    REQUIRE(opened.ok());
    auto socket = std::move(*opened);
    REQUIRE_OK(socket->Bind(Loopback(AF_INET)));
    REQUIRE_OK(socket->Listen());
    executor.event_loop()
        .PostDelayedTask([&] { executor.Shutdown(); },
                         base::TimeDelta::FromMilliseconds(2))
        .Detach();
    co_await coro::try_([&]() -> coro::Task<void> {
      (void)co_await socket->async_accept();
      REQUIRE(false);
    }).finally([&]() -> coro::Task<void> {
      REQUIRE_OK(co_await socket->async_close());
      drained = true;
    });
  });
  REQUIRE(drained);
}
#endif

}  // namespace

int main(int argc, char**) {
  if (argc > 1) {
    ConcurrentConnections();
    return 0;
  }
  for (int family : {AF_INET, AF_INET6}) {
    for (bool readiness : {false, true}) {
      std::cout << "TCP stream/half-close " << family << ' ' << readiness
                << std::endl;
      StreamAndHalfClose(family, readiness);
    }
  }
  std::cout << "TCP pending close" << std::endl;
  ClosePending(false);
  ClosePending(true);
  std::cout << "TCP refusal" << std::endl;
  RejectionAndRefusal();
  CloseConnecting();
  std::cout << "TCP callback exception" << std::endl;
  CallbackException();
  std::cout << "TCP concurrent connections" << std::endl;
  ConcurrentConnections();
#if BASE_ENABLE_COROUTINES
  std::cout << "TCP coroutine operations" << std::endl;
  for (auto mode : {base::CoroutineResumeMode::kCorralFifo,
                    base::CoroutineResumeMode::kBaseChained}) {
    CoroutineOperations(mode);
    ShutdownCancelsAccept(mode);
  }
#endif
  std::cout << "TCP socket tests passed" << std::endl;
}
