#pragma once

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include <array>
#include <cstdint>
#include <cstring>
#include <string>

namespace base {

// Numeric IP address, independent of a transport kernel. Parsing does not
// resolve host names or normalize IPv4-mapped IPv6 addresses.
class IpAddress {
 public:
  IpAddress() = default;
  explicit IpAddress(const in_addr& value) : family_(AF_INET) {
    std::memcpy(bytes_.data(), &value, sizeof(value));
  }
  explicit IpAddress(const in6_addr& value) : family_(AF_INET6) {
    std::memcpy(bytes_.data(), &value, sizeof(value));
  }
  static IpAddress Any4() { return IpAddress(in_addr{}); }
  bool FromString(const std::string& text) {
    for (int family : {AF_INET6, AF_INET}) {
      if (inet_pton(family, text.c_str(), bytes_.data()) > 0) {
        family_ = family;
        return true;
      }
    }
    return false;
  }
  bool IsInitialized() const { return family_ != AF_UNSPEC; }
  bool IsIPv6() const { return family_ == AF_INET6; }
  bool IsIPv4() const { return family_ == AF_INET; }
  std::string ToString() const {
    if (!IsInitialized()) {
      return {};
    }
    char text[INET6_ADDRSTRLEN] = {};
    inet_ntop(family_, bytes_.data(), text, sizeof(text));
    return text;
  }
  friend bool operator==(const IpAddress& a, const IpAddress& b) {
    return a.family_ == b.family_ &&
           (!a.IsInitialized() || std::memcmp(a.bytes_.data(), b.bytes_.data(),
                                              a.IsIPv4() ? 4 : 16) == 0);
  }

 private:
  int family_ = AF_UNSPEC;
  std::array<unsigned char, 16> bytes_{};
};

// Address value used at connection setup; it owns no socket or native handle.
class SocketAddress {
 public:
  SocketAddress() = default;
  SocketAddress(IpAddress host, uint16_t port) : host_(host), port_(port) {}
  const IpAddress& host() const { return host_; }
  uint16_t port() const { return port_; }
  std::string ToString() const {
    if (!host_.IsInitialized()) {
      return {};
    }
    return (host_.IsIPv6() ? "[" + host_.ToString() + "]" : host_.ToString()) +
           ":" + std::to_string(port_);
  }

 private:
  IpAddress host_;
  uint16_t port_ = 0;
};

}  // namespace base
