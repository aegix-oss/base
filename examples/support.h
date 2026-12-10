#ifndef BASE_EXAMPLES_SUPPORT_H_
#define BASE_EXAMPLES_SUPPORT_H_

#if defined(_WIN32)
#include <windows.h>
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

#include "base/examples/console_logger.h"

namespace base {
namespace examples {
inline void Check(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAILED: " << message << '\n';
    std::abort();
  }
}

class Network {
 public:
  Network() {
#if defined(_WIN32)
    WSADATA data;
    Check(WSAStartup(MAKEWORD(2, 2), &data) == 0, "WSAStartup");
#endif
  }
  ~Network() {
#if defined(_WIN32)
    WSACleanup();
#endif
  }
};

#if defined(_WIN32)
using SocketHandle = SOCKET;
inline constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
inline constexpr SocketHandle kInvalidSocket = -1;
#endif

inline bool WouldBlock() {
#if defined(_WIN32)
  return WSAGetLastError() == WSAEWOULDBLOCK;
#else
  return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

class UdpSocket {
 public:
  UdpSocket() : fd(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)) {
    Check(fd != kInvalidSocket, "socket");
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Check(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
          "bind");
#if defined(_WIN32)
    int size = sizeof(address);
    u_long nonblocking = 1;
    Check(ioctlsocket(fd, FIONBIO, &nonblocking) == 0, "FIONBIO");
#else
    socklen_t size = sizeof(address);
    Check(fcntl(fd, F_SETFL, O_NONBLOCK) == 0, "O_NONBLOCK");
#endif
    Check(getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) == 0,
          "getsockname");
    const int buffer_size = 1024 * 1024;
    Check(setsockopt(fd, SOL_SOCKET, SO_RCVBUF,
                     reinterpret_cast<const char*>(&buffer_size),
                     sizeof(buffer_size)) == 0,
          "SO_RCVBUF");
  }
  ~UdpSocket() {
#if defined(_WIN32)
    closesocket(fd);
#else
    close(fd);
#endif
  }
  UdpSocket(const UdpSocket&) = delete;
  UdpSocket& operator=(const UdpSocket&) = delete;
  SocketHandle fd;
  sockaddr_in address{};
};

inline double CpuMilliseconds() {
#if defined(_WIN32)
  FILETIME creation, exit, kernel, user;
  Check(GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user),
        "GetProcessTimes");
  const auto value = [](FILETIME time) {
    return (uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
  };
  return (value(kernel) + value(user)) / 10000.0;
#else
  rusage usage{};
  Check(getrusage(RUSAGE_SELF, &usage) == 0, "getrusage");
  return (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000.0 +
         (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000.0;
#endif
}

// Supplemental Windows metric for short bursts hidden by CPU-time accounting.
// Do not convert cycles to seconds: frequency and processor assignment vary.
inline uint64_t CpuCycles() {
#if defined(_WIN32)
  ULONG64 cycles = 0;
  Check(QueryProcessCycleTime(GetCurrentProcess(), &cycles),
        "QueryProcessCycleTime");
  return cycles;
#else
  return 0;
#endif
}

struct Samples {
  void Add(int64_t value) {
    Check(value >= 0, "early callback");
    values.push_back(value);
  }
  void Print(const char* prefix) {
    if (values.empty()) {
      return;
    }
    std::sort(values.begin(), values.end());
    std::cout << ',' << prefix << "_samples=" << values.size() << ',' << prefix
              << "_p50_us=" << values[values.size() / 2] << ',' << prefix
              << "_p60_us=" << values[values.size() * 60 / 100] << ',' << prefix
              << "_p70_us=" << values[values.size() * 70 / 100] << ',' << prefix
              << "_p80_us=" << values[values.size() * 80 / 100] << ',' << prefix
              << "_p90_us=" << values[values.size() * 90 / 100] << ',' << prefix
              << "_p95_us=" << values[values.size() * 95 / 100] << ',' << prefix
              << "_p99_us=" << values[values.size() * 99 / 100] << ',' << prefix
              << "_max_us=" << values.back();
  }
  std::vector<int64_t> values;
};
}  // namespace examples
}  // namespace base
#endif  // BASE_EXAMPLES_SUPPORT_H_
