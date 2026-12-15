#include "common.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

namespace {
using namespace io_compare;
#ifdef _WIN32
using Fd = SOCKET;
constexpr Fd kInvalid = INVALID_SOCKET;
#else
using Fd = int;
constexpr Fd kInvalid = -1;
#endif

void Close(Fd fd) {
#ifdef _WIN32
  closesocket(fd);
#else
  close(fd);
#endif
}

struct OwnedSocket {
  Fd fd = kInvalid;
  ~OwnedSocket() { if (fd != kInvalid) Close(fd); }
};

sockaddr_in Address(in_addr host, uint16_t port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr = host;
  address.sin_port = htons(port);
  return address;
}

void Configure(Fd fd, bool tcp) {
  const int capacity = 1024 * 1024;
  Require(setsockopt(fd, SOL_SOCKET, SO_RCVBUF,
                    reinterpret_cast<const char*>(&capacity), sizeof(capacity)) == 0,
          "peer receive buffer setup failed");
  Require(setsockopt(fd, SOL_SOCKET, SO_SNDBUF,
                    reinterpret_cast<const char*>(&capacity), sizeof(capacity)) == 0,
          "peer send buffer setup failed");
  const int enabled = 1;
#ifdef SO_NOSIGPIPE
  Require(setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) == 0,
          "peer SIGPIPE setup failed");
#endif
  if (tcp) {
    Require(setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
                      reinterpret_cast<const char*>(&enabled), sizeof(enabled)) == 0,
            "peer TCP_NODELAY failed");
  }
#ifdef _WIN32
  DWORD timeout = 10000;
#else
  timeval timeout{10, 0};
#endif
  Require(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                    reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0,
          "peer timeout setup failed");
}

void SendAll(Fd fd, const std::byte* data, size_t size,
             const sockaddr_in* destination) {
  size_t offset = 0;
  do {
    const auto* bytes = reinterpret_cast<const char*>(data + offset);
    const auto count = destination
        ? sendto(fd, bytes, static_cast<int>(size), 0,
                 reinterpret_cast<const sockaddr*>(destination), sizeof(*destination))
        : send(fd, bytes, static_cast<int>(size - offset),
#ifdef MSG_NOSIGNAL
               MSG_NOSIGNAL
#else
               0
#endif
          );
    Require(count > 0, "peer send failed");
    offset += static_cast<size_t>(count);
    if (destination) Require(offset == size, "partial UDP send");
  } while (offset != size);
}

void Run(const Options& options) {
  std::cout << "PEER_CPU " << PinThread(0) << std::endl;
  const bool udp = options.test.starts_with("udp_");
  const bool sender = options.test.ends_with("_receive");
  OwnedSocket socket{::socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, 0)};
  Require(socket.fd != kInvalid, "peer socket failed");
  Configure(socket.fd, !udp);
  auto address = Address(sender ? options.remote : options.local,
                         sender ? options.port : (udp ? 41302 : 0));
  if (sender) {
    auto source = Address(options.local, udp ? 41301 : 0);
    Require(bind(socket.fd, reinterpret_cast<sockaddr*>(&source), sizeof(source)) == 0,
            "peer source bind failed");
    if (!udp) Require(connect(socket.fd, reinterpret_cast<sockaddr*>(&address),
                              sizeof(address)) == 0, "peer connect failed");
  } else {
    Require(bind(socket.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
            "peer bind failed");
#ifdef _WIN32
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    Require(getsockname(socket.fd, reinterpret_cast<sockaddr*>(&address), &length) == 0,
            "peer address query failed");
    if (!udp) Require(listen(socket.fd, 8) == 0, "peer listen failed");
    std::cout << "LISTEN " << ntohs(address.sin_port) << std::endl;
    if (!udp) {
      Fd accepted = accept(socket.fd, nullptr, nullptr);
      Require(accepted != kInvalid, "peer accept failed");
      Close(socket.fd);
      socket.fd = accepted;
      Configure(socket.fd, true);
    }
  }
  std::array<std::byte, 65535> buffer;
  if (sender) {
    const auto start = Clock::now() + 50ms;
    uint64_t sequence = 0;
    for (uint64_t frame = 0; frame < options.Frames(); ++frame) {
      std::this_thread::sleep_until(FrameTime(start, frame));
      const auto size = FrameSize(frame);
      Fill(buffer.data(), size, FrameEnd(frame));
      for (size_t offset = 0; offset < size;) {
        const auto count = udp ? std::min<size_t>(1200, size - offset) : size;
        if (udp) {
          Store64(buffer.data() + offset, sequence++);
          Store64(buffer.data() + offset + 8, FrameEnd(frame) + offset);
        }
        SendAll(socket.fd, buffer.data() + offset, count, udp ? &address : nullptr);
        offset += count;
      }
    }
    if (!udp) {
#ifdef _WIN32
      shutdown(socket.fd, SD_SEND);
#else
      shutdown(socket.fd, SHUT_WR);
#endif
      Require(recv(socket.fd, reinterpret_cast<char*>(buffer.data()), 1, 0) == 0,
              "peer expected final EOF");
    }
    std::cout << "{\"peer\":\"send\",\"bytes\":" << FrameEnd(options.Frames()) << "}\n";
  } else {
    Verifier verifier;
    while (verifier.bytes() < FrameEnd(options.Frames())) {
      const auto count = recv(socket.fd, reinterpret_cast<char*>(buffer.data()),
                              static_cast<int>(buffer.size()), 0);
      Require(count > 0, "peer receive failed, timed out, or ended early");
      verifier.Consume(buffer.data(), static_cast<size_t>(count), udp);
    }
    Require(verifier.bytes() == FrameEnd(options.Frames()), "peer byte count mismatch");
    std::cout << "{\"peer\":\"receive\",\"bytes\":" << verifier.bytes() << "}\n";
  }
}
}  // namespace

int main(int argc, char** argv) {
  try {
#ifdef _WIN32
    WSADATA data{};
    io_compare::Require(WSAStartup(MAKEWORD(2, 2), &data) == 0, "WSAStartup failed");
#endif
    Run(io_compare::Options::Parse(argc, argv));
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
