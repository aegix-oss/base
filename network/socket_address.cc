#include "base/network/socket_address.h"

#include <cstddef>

namespace base {

StatusOr<SocketAddress> SocketAddress::FromNative(const sockaddr* address,
                                                  size_t length) {
  if (!address ||
      length < offsetof(sockaddr, sa_family) + sizeof(address->sa_family)) {
    return InvalidArgumentError("missing socket address");
  }
  if (address->sa_family == AF_INET && length >= sizeof(sockaddr_in)) {
    const auto* ip = reinterpret_cast<const sockaddr_in*>(address);
    return SocketAddress(IpAddress(ip->sin_addr), ntohs(ip->sin_port));
  }
  if (address->sa_family == AF_INET6 && length >= sizeof(sockaddr_in6)) {
    const auto* ip = reinterpret_cast<const sockaddr_in6*>(address);
    return SocketAddress(IpAddress(ip->sin6_addr), ntohs(ip->sin6_port),
                         ip->sin6_scope_id);
  }
  return InvalidArgumentError("invalid socket address family or length");
}

}  // namespace base
