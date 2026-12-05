#include "ice_route.h"

#include <cstring>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
// IP Helper needs the Winsock address types above.
#include <iphlpapi.h>
#elif defined(__APPLE__) || defined(__linux__)
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#ifdef __APPLE__
#include <SystemConfiguration/SystemConfiguration.h>
#else
#include <sys/time.h>
#ifdef __OHOS__
// The HarmonyOS kernel UAPI and libc both define sockaddr_storage.
#define sockaddr_storage __kernel_sockaddr_storage
#include <linux/socket.h>
#undef sockaddr_storage
#endif
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <unistd.h>
#endif
#endif

namespace minirtc {
namespace {

#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
const void* AddressBytes(const sockaddr& addr) {
  if (addr.sa_family == AF_INET)
    return &reinterpret_cast<const sockaddr_in&>(addr).sin_addr;
  return &reinterpret_cast<const sockaddr_in6&>(addr).sin6_addr;
}

size_t AddressSize(const sockaddr& addr) {
  return addr.sa_family == AF_INET ? sizeof(in_addr) : sizeof(in6_addr);
}

bool SameIp(const sockaddr& a, const sockaddr& b) {
  return a.sa_family == b.sa_family &&
         std::memcmp(AddressBytes(a), AddressBytes(b), AddressSize(a)) == 0;
}

unsigned ScopeId(const sockaddr& addr) {
  return addr.sa_family == AF_INET6
             ? reinterpret_cast<const sockaddr_in6&>(addr).sin6_scope_id
             : 0;
}
#endif

#ifdef _WIN32
SOCKADDR_INET RouteAddress(const sockaddr& addr) {
  SOCKADDR_INET result{};
  if (addr.sa_family == AF_INET) {
    result.Ipv4.sin_family = AF_INET;
    result.Ipv4.sin_addr = reinterpret_cast<const sockaddr_in&>(addr).sin_addr;
  } else {
    result.Ipv6.sin6_family = AF_INET6;
    result.Ipv6.sin6_addr =
        reinterpret_cast<const sockaddr_in6&>(addr).sin6_addr;
    result.Ipv6.sin6_scope_id = ScopeId(addr);
  }
  return result;
}

bool HasDirectRoute(const sockaddr& local, const sockaddr& remote) {
  const auto source = RouteAddress(local);
  const auto peer = RouteAddress(remote);
  MIB_IPFORWARD_ROW2 route{};
  SOCKADDR_INET best_source{};
  if (GetBestRoute2(nullptr, 0, &source, &peer, 0, &route, &best_source) !=
          NO_ERROR ||
      !SameIp(local, reinterpret_cast<const sockaddr&>(best_source)) ||
      route.NextHop.si_family != local.sa_family ||
      (ScopeId(local) && ScopeId(local) != route.InterfaceIndex) ||
      (ScopeId(remote) && ScopeId(remote) != route.InterfaceIndex))
    return false;

  const auto type = route.InterfaceLuid.Info.IfType;
  if (type != IF_TYPE_ETHERNET_CSMACD && type != IF_TYPE_IEEE80211 &&
      type != IF_TYPE_SOFTWARE_LOOPBACK)
    return false;
  const in6_addr zero{};
  const auto& next_hop = reinterpret_cast<const sockaddr&>(route.NextHop);
  return std::memcmp(AddressBytes(next_hop), &zero, AddressSize(local)) == 0;
}

#elif defined(__APPLE__) || defined(__linux__)
unsigned SourceInterface(const sockaddr& local, const sockaddr& remote) {
  ifaddrs* addresses = nullptr;
  if (getifaddrs(&addresses) != 0) return 0;
  unsigned result = 0;
  for (const ifaddrs* it = addresses; it; it = it->ifa_next) {
    if (!it->ifa_addr || !(it->ifa_flags & IFF_UP) ||
        (it->ifa_flags & IFF_POINTOPOINT) || !SameIp(local, *it->ifa_addr))
      continue;
    const unsigned index = if_nametoindex(it->ifa_name);
    if ((ScopeId(local) && ScopeId(local) != index) ||
        (ScopeId(remote) && ScopeId(remote) != index))
      continue;
    if (result && result != index) {
      result = 0;
      break;
    }
    result = index;
  }
  freeifaddrs(addresses);
  return result;
}

#ifdef __APPLE__
sockaddr_storage RouteAddress(const sockaddr& addr, unsigned index) {
  sockaddr_storage result{};
  size_t size =
      addr.sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
  std::memcpy(&result, &addr, size);
  result.ss_len = static_cast<unsigned char>(size);
  if (addr.sa_family == AF_INET) {
    reinterpret_cast<sockaddr_in&>(result).sin_port = 0;
  } else {
    auto& v6 = reinterpret_cast<sockaddr_in6&>(result);
    v6.sin6_port = 0;
    if (IN6_IS_ADDR_LINKLOCAL(&v6.sin6_addr)) v6.sin6_scope_id = index;
  }
  return result;
}

bool HasDirectRoute(const sockaddr& local, const sockaddr& remote) {
  const unsigned index = SourceInterface(local, remote);
  if (!index) return false;
  auto source = RouteAddress(local, index);
  auto peer = RouteAddress(remote, index);
  // Query the route of the existing ICE socket's address pair. Opening a
  // separate connection can select a different source or interface.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  auto ref = SCNetworkReachabilityCreateWithAddressPair(
      nullptr, reinterpret_cast<const sockaddr*>(&source),
      reinterpret_cast<const sockaddr*>(&peer));
  if (!ref) return false;
  SCNetworkReachabilityFlags flags{};
  const bool known = SCNetworkReachabilityGetFlags(ref, &flags);
#pragma clang diagnostic pop
  CFRelease(ref);
  return known && (flags & kSCNetworkReachabilityFlagsReachable) &&
         !(flags & kSCNetworkReachabilityFlagsConnectionRequired) &&
         (flags & (kSCNetworkReachabilityFlagsIsDirect |
                   kSCNetworkReachabilityFlagsIsLocalAddress));
}
#else
// Ask for the route the kernel would actually use with this source. Binding
// the query to an output interface could hide a preferred route via a gateway.
struct RouteQuery {
  nlmsghdr header{};
  rtmsg route{};
  char attributes[2 * RTA_SPACE(sizeof(in6_addr)) +
                  RTA_SPACE(sizeof(unsigned))]{};

  void Add(unsigned short type, const void* value, size_t size) {
    auto* attr = reinterpret_cast<rtattr*>(reinterpret_cast<char*>(this) +
                                           NLMSG_ALIGN(header.nlmsg_len));
    attr->rta_type = type;
    attr->rta_len = RTA_LENGTH(size);
    std::memcpy(RTA_DATA(attr), value, size);
    header.nlmsg_len = NLMSG_ALIGN(header.nlmsg_len) + RTA_SPACE(size);
  }
};

bool HasDirectRoute(const sockaddr& local, const sockaddr& remote) {
  const unsigned index = SourceInterface(local, remote);
  if (!index) return false;
  RouteQuery query{};
  query.header.nlmsg_len = NLMSG_LENGTH(sizeof(rtmsg));
  query.header.nlmsg_type = RTM_GETROUTE;
  query.header.nlmsg_flags = NLM_F_REQUEST;
  query.header.nlmsg_seq = 1;
  query.route.rtm_family = local.sa_family;
  const auto size = AddressSize(local);
  query.route.rtm_src_len = query.route.rtm_dst_len = size * 8;
  query.Add(RTA_SRC, AddressBytes(local), size);
  query.Add(RTA_DST, AddressBytes(remote), size);
  if (local.sa_family == AF_INET6 &&
      IN6_IS_ADDR_LINKLOCAL(
          &reinterpret_cast<const sockaddr_in6&>(remote).sin6_addr))
    query.Add(RTA_OIF, &index, sizeof(index));

  const int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
  if (fd < 0) return false;
  const timeval timeout{0, 100000};
  sockaddr_nl kernel{};
  kernel.nl_family = AF_NETLINK;
  alignas(nlmsghdr) char reply[8192];
  ssize_t length = -1;
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
      sendto(fd, &query, query.header.nlmsg_len, 0,
             reinterpret_cast<const sockaddr*>(&kernel), sizeof(kernel)) >= 0) {
    length = recv(fd, reply, sizeof(reply), 0);
  }
  close(fd);
  if (length <= 0) return false;
  const auto* header = reinterpret_cast<const nlmsghdr*>(reply);
  if (!NLMSG_OK(header, length) || header->nlmsg_type != RTM_NEWROUTE ||
      header->nlmsg_len < NLMSG_LENGTH(sizeof(rtmsg)))
    return false;
  const auto* route = static_cast<const rtmsg*>(NLMSG_DATA(header));
  if (route->rtm_family != local.sa_family ||
      (route->rtm_type != RTN_UNICAST && route->rtm_type != RTN_LOCAL))
    return false;
  unsigned output = 0;
  int remaining = RTM_PAYLOAD(header);
  for (auto* attr = RTM_RTA(route); RTA_OK(attr, remaining);
       attr = RTA_NEXT(attr, remaining)) {
    if (attr->rta_type == RTA_GATEWAY || attr->rta_type == RTA_VIA ||
        attr->rta_type == RTA_MULTIPATH)
      return false;
    if (attr->rta_type == RTA_OIF && RTA_PAYLOAD(attr) == sizeof(output))
      std::memcpy(&output, RTA_DATA(attr), sizeof(output));
  }
  return remaining == 0 && output == index;
}
#endif
#endif
}  // namespace

bool IsOnLinkIceRoute(const sockaddr& local, const sockaddr& remote) {
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
  if ((local.sa_family == AF_INET || local.sa_family == AF_INET6) &&
      local.sa_family == remote.sa_family)
    return HasDirectRoute(local, remote);
#endif
  return false;
}

}  // namespace minirtc
