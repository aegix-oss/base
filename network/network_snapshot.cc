#include "base/network/network_monitor.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <tuple>

#if defined(_WIN32)
#include <iphlpapi.h>
#include <netioapi.h>
#include <windows.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <net/route.h>
#include <sys/sysctl.h>
#endif
#endif

namespace base {
namespace {
NetworkAddress Address(const sockaddr* native, uint8_t prefix = 0) {
  NetworkAddress result;
  result.prefix_length = prefix;
  if (native && native->sa_family == AF_INET) {
    result.address =
        IpAddress(reinterpret_cast<const sockaddr_in*>(native)->sin_addr);
  } else if (native && native->sa_family == AF_INET6) {
    const auto* v6 = reinterpret_cast<const sockaddr_in6*>(native);
    result.address = IpAddress(v6->sin6_addr);
    result.scope_id = v6->sin6_scope_id;
  }
  return result;
}

uint8_t Prefix(const IpAddress& mask) {
  uint8_t count = 0;
  if (!mask.IsInitialized()) {
    return count;
  }
  for (size_t i = 0; i < (mask.IsIPv4() ? 4u : 16u); ++i) {
    count += static_cast<uint8_t>(std::popcount(mask.data()[i]));
  }
  return count;
}

void Normalize(NetworkSnapshot& snapshot) {
  for (auto& interface : snapshot.interfaces) {
    auto key = [](const NetworkAddress& a) {
      return std::tuple(a.address.ToString(), a.scope_id, a.prefix_length);
    };
    std::sort(interface.addresses.begin(), interface.addresses.end(),
              [&](const auto& a, const auto& b) { return key(a) < key(b); });
    std::erase_if(interface.addresses,
                  [](const auto& a) { return !a.address.IsInitialized(); });
    interface.addresses.erase(
        std::unique(interface.addresses.begin(), interface.addresses.end()),
        interface.addresses.end());
  }
  std::sort(snapshot.interfaces.begin(), snapshot.interfaces.end(),
            [](const auto& a, const auto& b) { return a.index < b.index; });
  auto key = [](const NetworkRoute& r) {
    return std::tuple(r.interface_index, r.destination.address.ToString(),
                      r.destination.scope_id, r.destination.prefix_length,
                      r.gateway.ToString(), r.metric);
  };
  std::sort(snapshot.routes.begin(), snapshot.routes.end(),
            [&](const auto& a, const auto& b) { return key(a) < key(b); });
  snapshot.routes.erase(
      std::unique(snapshot.routes.begin(), snapshot.routes.end()),
      snapshot.routes.end());
}

#if defined(__linux__) || defined(__ANDROID__)
void ReadProcRoutes(NetworkSnapshot& snapshot) {
  // These views expose the main IPv4 table and visible IPv6 routes. Android
  // may deny them; availability is explicit rather than pretending no routes.
  std::ifstream v4("/proc/net/route");
  snapshot.ipv4_routes_available = v4.is_open();
  std::string line;
  std::getline(v4, line);  // column names
  while (std::getline(v4, line)) {
    std::istringstream row(line);
    std::string name;
    uint32_t destination, gateway, flags, refs, use, metric, mask;
    if (!(row >> name >> std::hex >> destination >> gateway >> flags >>
          std::dec >> refs >> use >> metric >> std::hex >> mask)) {
      continue;
    }
    if (!(flags & 1)) {
      continue;
    }
    in_addr dst{}, next{}, netmask{};
    std::memcpy(&dst, &destination, 4);
    std::memcpy(&next, &gateway, 4);
    std::memcpy(&netmask, &mask, 4);
    snapshot.routes.push_back({if_nametoindex(name.c_str()),
                               {IpAddress(dst), 0, Prefix(IpAddress(netmask))},
                               IpAddress(next),
                               metric});
  }
  std::ifstream v6("/proc/net/ipv6_route");
  snapshot.ipv6_routes_available = v6.is_open();
  auto parse6 = [](const std::string& hex) {
    std::string text;
    for (size_t i = 0; i < hex.size(); ++i) {
      if (i && i % 4 == 0) {
        text += ':';
      }
      text += hex[i];
    }
    IpAddress address;
    address.FromString(text);
    return address;
  };
  while (std::getline(v6, line)) {
    std::istringstream row(line);
    std::string dst, source, next, name;
    unsigned prefix, source_prefix, metric, refs, use, flags;
    if (!(row >> dst >> std::hex >> prefix >> source >> source_prefix >> next >>
          metric >> refs >> use >> flags >> name)) {
      continue;
    }
    if (!(flags & 1) || prefix > 128) {
      continue;
    }
    snapshot.routes.push_back({if_nametoindex(name.c_str()),
                               {parse6(dst), 0, static_cast<uint8_t>(prefix)},
                               parse6(next),
                               metric});
  }
}

#elif defined(__APPLE__)
void ReadDarwinRoutes(NetworkSnapshot& snapshot) {
  int mib[] = {CTL_NET, PF_ROUTE, 0, AF_UNSPEC, NET_RT_DUMP, 0};
  size_t size = 0;
  if (sysctl(mib, 6, nullptr, &size, nullptr, 0) < 0 ||
      size > 16 * 1024 * 1024) {
    return;
  }
  std::vector<char> buffer(size);
  if (sysctl(mib, 6, buffer.data(), &size, nullptr, 0) < 0) {
    return;
  }
  snapshot.ipv4_routes_available = snapshot.ipv6_routes_available = true;
  for (size_t offset = 0; offset + sizeof(rt_msghdr) <= size;) {
    const auto* header =
        reinterpret_cast<const rt_msghdr*>(buffer.data() + offset);
    if (header->rtm_msglen < sizeof(rt_msghdr) ||
        offset + header->rtm_msglen > size) {
      break;
    }
    const char* cursor = reinterpret_cast<const char*>(header + 1);
    const char* end = buffer.data() + offset + header->rtm_msglen;
    const sockaddr* addresses[RTAX_MAX]{};
    for (int i = 0; i < RTAX_MAX; ++i) {
      if (!(header->rtm_addrs & (1 << i))) {
        continue;
      }
      if (cursor + 2 > end) {
        break;
      }
      const auto* address = reinterpret_cast<const sockaddr*>(cursor);
      size_t length = address->sa_len;
      size_t stride = length
                          ? ((length + sizeof(long) - 1) & ~(sizeof(long) - 1))
                          : sizeof(long);
      if (cursor + stride > end) {
        break;
      }
      addresses[i] = address;
      cursor += stride;
    }
    auto* dst = addresses[RTAX_DST];
    if ((header->rtm_flags & RTF_UP) && dst &&
        ((dst->sa_family == AF_INET && dst->sa_len >= sizeof(sockaddr_in)) ||
         (dst->sa_family == AF_INET6 && dst->sa_len >= sizeof(sockaddr_in6)))) {
      auto destination = Address(dst);
      sockaddr_storage mask{};
      if (const auto* native = addresses[RTAX_NETMASK]) {
        std::memcpy(&mask, native,
                    std::min<size_t>(native->sa_len, sizeof(mask)));
        reinterpret_cast<sockaddr*>(&mask)->sa_family = dst->sa_family;
        destination.prefix_length =
            Prefix(Address(reinterpret_cast<sockaddr*>(&mask)).address);
      } else if (header->rtm_flags & RTF_HOST) {
        destination.prefix_length = dst->sa_family == AF_INET ? 32 : 128;
      }
      IpAddress gateway =
          destination.address.IsIPv4() ? IpAddress::Any4() : IpAddress::Any6();
      if (auto* next = addresses[RTAX_GATEWAY];
          next && ((next->sa_family == AF_INET &&
                    next->sa_len >= sizeof(sockaddr_in)) ||
                   (next->sa_family == AF_INET6 &&
                    next->sa_len >= sizeof(sockaddr_in6)))) {
        gateway = Address(next).address;
      }
      snapshot.routes.push_back(
          {header->rtm_index, destination, gateway,
           static_cast<uint32_t>(header->rtm_rmx.rmx_hopcount)});
    }
    offset += header->rtm_msglen;
  }
}
#endif
}  // namespace

bool NetworkSnapshot::SameNetwork(const NetworkSnapshot& other) const {
  return interfaces == other.interfaces && routes == other.routes &&
         ipv4_routes_available == other.ipv4_routes_available &&
         ipv6_routes_available == other.ipv6_routes_available;
}

StatusOr<NetworkSnapshot> GetNetworkSnapshot() {
  NetworkSnapshot snapshot;
#if defined(_WIN32)
  ULONG size = 16384;
  std::vector<unsigned char> bytes(size);
  ULONG error = ERROR_BUFFER_OVERFLOW;
  for (int attempt = 0; attempt < 4 && error == ERROR_BUFFER_OVERFLOW;
       ++attempt) {
    if (size > 16 * 1024 * 1024) {
      return ResourceExhaustedError("Adapter snapshot too large");
    }
    bytes.resize(size);
    error = GetAdaptersAddresses(
        AF_UNSPEC, GAA_FLAG_INCLUDE_PREFIX, nullptr,
        reinterpret_cast<IP_ADAPTER_ADDRESSES*>(bytes.data()), &size);
  }
  if (error != NO_ERROR && error != ERROR_NO_DATA) {
    return UnavailableError("GetAdaptersAddresses failed: " +
                            std::to_string(error));
  }
  if (error == NO_ERROR) {
    for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(bytes.data());
         adapter; adapter = adapter->Next) {
      NetworkInterface entry;
      entry.index = adapter->IfIndex ? adapter->IfIndex : adapter->Ipv6IfIndex;
      entry.ipv6_index = adapter->Ipv6IfIndex;
      entry.name = adapter->AdapterName;
      entry.up = adapter->OperStatus == IfOperStatusUp;
      entry.mtu = adapter->Mtu;
      for (auto* address = adapter->FirstUnicastAddress; address;
           address = address->Next) {
        entry.addresses.push_back(
            Address(address->Address.lpSockaddr, address->OnLinkPrefixLength));
      }
      snapshot.interfaces.push_back(std::move(entry));
    }
  }
  for (ADDRESS_FAMILY family : {AF_INET, AF_INET6}) {
    MIB_IPFORWARD_TABLE2* table = nullptr;
    if (GetIpForwardTable2(family, &table) != NO_ERROR) {
      continue;
    }
    std::unique_ptr<MIB_IPFORWARD_TABLE2, decltype(&FreeMibTable)> owned_table(
        table, FreeMibTable);
    if (family == AF_INET) {
      snapshot.ipv4_routes_available = true;
    } else {
      snapshot.ipv6_routes_available = true;
    }
    for (ULONG i = 0; i < table->NumEntries; ++i) {
      const auto& row = table->Table[i];
      snapshot.routes.push_back(
          {row.InterfaceIndex,
           Address(
               reinterpret_cast<const sockaddr*>(&row.DestinationPrefix.Prefix),
               row.DestinationPrefix.PrefixLength),
           Address(reinterpret_cast<const sockaddr*>(&row.NextHop)).address,
           row.Metric});
    }
  }
#else
  ifaddrs* raw = nullptr;
  if (getifaddrs(&raw) < 0) {
    return ErrnoToStatus(errno, "getifaddrs");
  }
  std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> owned(raw, freeifaddrs);
  std::map<uint32_t, NetworkInterface> interfaces;
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  struct FdOwner {
    int fd;
    ~FdOwner() {
      if (fd >= 0) {
        close(fd);
      }
    }
  } fd_owner{fd};
  for (const auto* item = raw; item; item = item->ifa_next) {
    const uint32_t index = if_nametoindex(item->ifa_name);
    if (!index) {
      continue;
    }
    auto& entry = interfaces[index];
    entry.index = index;
    entry.ipv6_index = index;
    entry.name = item->ifa_name;
    entry.up = (item->ifa_flags & IFF_UP) != 0;
    auto address = Address(item->ifa_addr);
    if (address.address.IsInitialized()) {
      address.prefix_length = Prefix(Address(item->ifa_netmask).address);
      entry.addresses.push_back(std::move(address));
    }
    ifreq request{};
    std::strncpy(request.ifr_name, item->ifa_name, IFNAMSIZ - 1);
    if (fd >= 0 && ioctl(fd, SIOCGIFMTU, &request) == 0) {
      entry.mtu = static_cast<uint32_t>(request.ifr_mtu);
    }
  }
  for (auto& [index, entry] : interfaces) {
    snapshot.interfaces.push_back(std::move(entry));
  }
#if defined(__APPLE__)
  ReadDarwinRoutes(snapshot);
#else
  ReadProcRoutes(snapshot);
#endif
#endif
  Normalize(snapshot);
  return snapshot;
}
}  // namespace base
