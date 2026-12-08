#include "ice_server_resolver.h"

#include <cstring>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
// IP Helper needs the Winsock address types above.
#include <iphlpapi.h>
#endif

namespace minirtc {

#if defined(_WIN32)
namespace {

// An adapter that carries ICE host candidates, with the DNS server it uses.
struct AdapterDns {
  in_addr local;
  sockaddr_in server;
  ULONG metric;
};

// The proxy TUN adapter is up as well; its own address is a fake-IP.
std::vector<AdapterDns> PhysicalAdapterDns() {
  std::vector<AdapterDns> result;
  ULONG size = 15 * 1024;
  std::vector<unsigned char> buffer(size);
  for (int attempt = 0; attempt < 3; ++attempt) {
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    const ULONG status = GetAdaptersAddresses(
        AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST, nullptr,
        adapters, &size);
    if (status == ERROR_BUFFER_OVERFLOW) {
      buffer.assign(size, 0);
      continue;
    }
    if (status != NO_ERROR) return {};
    for (auto* it = adapters; it; it = it->Next) {
      if (it->OperStatus != IfOperStatusUp ||
          it->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
        continue;
      AdapterDns entry{};
      entry.metric = it->Ipv4Metric;
      bool has_local = false;
      for (auto* unicast = it->FirstUnicastAddress; unicast;
           unicast = unicast->Next) {
        const auto* address = unicast->Address.lpSockaddr;
        if (address && address->sa_family == AF_INET) {
          entry.local =
              reinterpret_cast<const sockaddr_in*>(address)->sin_addr;
          has_local = true;
          break;
        }
      }
      for (auto* server = it->FirstDnsServerAddress; server;
           server = server->Next) {
        const auto* address = server->Address.lpSockaddr;
        if (address && address->sa_family == AF_INET &&
            server->Address.iSockaddrLength >= sizeof(sockaddr_in)) {
          entry.server = *reinterpret_cast<const sockaddr_in*>(address);
          break;
        }
      }
      char local[INET_ADDRSTRLEN] = {}, dns[INET_ADDRSTRLEN] = {};
      inet_ntop(AF_INET, &entry.local, local, sizeof(local));
      inet_ntop(AF_INET, &entry.server.sin_addr, dns, sizeof(dns));
      if (!has_local || !entry.server.sin_addr.s_addr ||
          IsProxyFakeIpv4(local) || IsProxyFakeIpv4(dns))
        continue;
      entry.server.sin_family = AF_INET;
      entry.server.sin_port = htons(53);
      result.push_back(entry);
    }
    break;
  }
  std::stable_sort(result.begin(), result.end(),
                   [](const AdapterDns& a, const AdapterDns& b) {
                     return a.metric < b.metric;
                   });
  return result;
}

// One exchange from a socket bound to the adapter: the strong-host model keeps
// the query off the TUN, so the proxy cannot substitute a fake-IP.
std::vector<std::string> QueryAdapterDns(const std::string& name,
                                         const AdapterDns& adapter) {
  std::vector<std::string> answers;
  const uint16_t id = static_cast<uint16_t>(GetTickCount() & 0xFFFF);
  const auto query = BuildDnsAQuery(name, id);
  if (query.empty()) return answers;

  const SOCKET handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (handle == INVALID_SOCKET) return answers;
  sockaddr_in source{};
  source.sin_family = AF_INET;
  source.sin_addr = adapter.local;
  DWORD timeout = 700;
  std::vector<uint8_t> buffer(512);
  bool usable = bind(handle, reinterpret_cast<const sockaddr*>(&source),
                     sizeof(source)) == 0 &&
                setsockopt(handle, SOL_SOCKET, SO_RCVTIMEO,
                           reinterpret_cast<const char*>(&timeout),
                           sizeof(timeout)) == 0;
  bool answered = false;
  for (int attempt = 0; usable && attempt < 2 && !answered; ++attempt) {
    if (sendto(handle, reinterpret_cast<const char*>(query.data()),
               static_cast<int>(query.size()), 0,
               reinterpret_cast<const sockaddr*>(&adapter.server),
               sizeof(adapter.server)) != static_cast<int>(query.size()))
      break;
    // Only the queried server may answer, and a foreign or stale datagram must
    // not consume the only wait. A reply without A records is still final.
    for (;;) {
      sockaddr_in from{};
      int from_size = sizeof(from);
      const int received =
          recvfrom(handle, reinterpret_cast<char*>(buffer.data()),
                   static_cast<int>(buffer.size()), 0,
                   reinterpret_cast<sockaddr*>(&from), &from_size);
      if (received <= 0) break;  // timeout
      const auto* reply = buffer.data();
      const bool mine = from.sin_family == AF_INET &&
                        from.sin_addr.s_addr == adapter.server.sin_addr.s_addr &&
                        received >= 12 &&
                        (uint16_t(reply[0]) << 8 | reply[1]) == id;
      if (!mine) continue;
      answered = true;
      answers = ParseDnsAAnswers(reply, size_t(received), id);
      break;
    }
  }
  closesocket(handle);
  return answers;
}
}  // namespace

std::vector<std::string> ResolveOutsideProxyTun(const std::string& server) {
  WSADATA data{};
  const bool started = WSAStartup(MAKEWORD(2, 2), &data) == 0;
  std::vector<std::string> result;
  int queried = 0;
  for (const auto& adapter : PhysicalAdapterDns()) {
    // The first two adapters in metric order bound the worst-case wait.
    if (queried++ == 2) break;
    for (auto& address : QueryAdapterDns(server, adapter)) {
      // A virtual adapter may forward to the proxy's resolver again.
      if (IsProxyFakeIpv4(address)) continue;
      if (std::find(result.begin(), result.end(), address) == result.end())
        result.push_back(std::move(address));
    }
    if (!result.empty()) break;
  }
  if (started) WSACleanup();
  result.resize(std::min(result.size(), size_t{4}));
  return result;
}

#else

std::vector<std::string> ResolveOutsideProxyTun(const std::string&) {
  return {};
}

#endif
}  // namespace minirtc
