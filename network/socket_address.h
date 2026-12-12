#ifndef BASE_NETWORK_SOCKET_ADDRESS_H_
#define BASE_NETWORK_SOCKET_ADDRESS_H_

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

#include "base/statusor.h"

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

  // IPv4 wildcard (0.0.0.0), typically used to bind every local IPv4 interface.
  static IpAddress Any4() { return IpAddress(in_addr{}); }

  // IPv6 wildcard (::), distinct from an uninitialized AF_UNSPEC address.
  static IpAddress Any6() { return IpAddress(in6_addr{}); }

  // Native AF_INET/AF_INET6, or AF_UNSPEC before initialization.
  int family() const noexcept { return family_; }

  // Borrow network-order address bytes: 4 for IPv4, 16 for IPv6. The pointer is
  // valid for this object's lifetime and carries no port or IPv6 scope ID.
  const unsigned char* data() const noexcept { return bytes_.data(); }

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

  SocketAddress(IpAddress host, uint16_t port, uint32_t scope_id = 0)
      : host_(host), port_(port), scope_id_(scope_id) {}

  const IpAddress& host() const { return host_; }

  uint16_t port() const { return port_; }

  // IPv6 interface scope (e.g. link-local zone), zero when no zone is needed.
  uint32_t scope_id() const { return scope_id_; }

  // Build a zero-initialized sockaddr_storage with network-order port and IPv6
  // scope preserved. Use native_size() when passing it to bind/sendmsg.
  sockaddr_storage ToNative() const noexcept {
    sockaddr_storage result{};
    if (host_.IsIPv4()) {
      auto* address = reinterpret_cast<sockaddr_in*>(&result);
      address->sin_family = AF_INET;
#if defined(__APPLE__)
      address->sin_len = sizeof(sockaddr_in);
#endif
      address->sin_port = htons(port_);
      std::memcpy(&address->sin_addr, host_.data(), sizeof(in_addr));
    } else if (host_.IsIPv6()) {
      auto* address = reinterpret_cast<sockaddr_in6*>(&result);
      address->sin6_family = AF_INET6;
#if defined(__APPLE__)
      address->sin6_len = sizeof(sockaddr_in6);
#endif
      address->sin6_port = htons(port_);
      address->sin6_scope_id = scope_id_;
      std::memcpy(&address->sin6_addr, host_.data(), sizeof(in6_addr));
    }
    return result;
  }

  // sizeof(sockaddr_in/in6), or zero for an uninitialized address.
  size_t native_size() const noexcept {
    return host_.IsIPv4()   ? sizeof(sockaddr_in)
           : host_.IsIPv6() ? sizeof(sockaddr_in6)
                            : 0;
  }

  // Validate family and buffer length, then copy a native endpoint to an owning
  // value. Null, truncated and unsupported-family inputs return
  // InvalidArgument.
  static StatusOr<SocketAddress> FromNative(const sockaddr* address,
                                            size_t length);

  // Compare host, host-order port and scope ID; no DNS resolution is performed.
  friend bool operator==(const SocketAddress&, const SocketAddress&) = default;

  std::string ToString() const {
    if (!host_.IsInitialized()) {
      return {};
    }
    return (host_.IsIPv6()
                ? "[" + host_.ToString() +
                      (scope_id_ ? "%" + std::to_string(scope_id_) : "") + "]"
                : host_.ToString()) +
           ":" + std::to_string(port_);
  }

 private:
  IpAddress host_;
  uint16_t port_ = 0;
  uint32_t scope_id_ = 0;
};

}  // namespace base

#endif  // BASE_NETWORK_SOCKET_ADDRESS_H_
