#ifndef _ICE_SERVER_RESOLVER_H_
#define _ICE_SERVER_RESOLVER_H_

#include <gio/gio.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <utility>

#include "ice_dns.h"
#include "ice_server_config.h"
#include "log.h"

namespace minirtc {

// Ask the DNS servers of the physical adapters directly, from sockets bound to
// each adapter, which a proxy TUN does not intercept. Returns only usable
// addresses; empty when the platform has no such path or none answered.
std::vector<std::string> ResolveOutsideProxyTun(const std::string& server);

// The relays and the STUN list ask for the same names within one connection.
inline std::vector<std::string> CachedResolveOutsideProxyTun(
    const std::string& server) {
  static std::mutex mutex;
  static std::map<std::string,
                  std::pair<std::chrono::steady_clock::time_point,
                            std::vector<std::string>>>
      cache;
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(mutex);
  if (cache.size() > 32) cache.erase(cache.begin());
  auto& entry = cache[server];
  if (entry.second.empty() || now - entry.first > std::chrono::seconds(30)) {
    entry = {now, ResolveOutsideProxyTun(server)};
    if (!entry.second.empty())
      LOG_INFO("ICE server [{}] resolved to [{}] outside the proxy TUN", server,
               entry.second.front());
  }
  return entry.second;
}

// Resolve once per hostname and bound DNS fan-out before registering relays.
inline std::vector<std::string> ResolveIceServerAddresses(
    const std::string& server) {
  constexpr size_t kMaxAddresses = 4;
  std::vector<std::string> addresses;

  if (server.empty()) {
    return addresses;
  }

  GInetAddress* literal = g_inet_address_new_from_string(server.c_str());
  if (literal != nullptr) {
    addresses.push_back(server);
    g_object_unref(literal);
    return addresses;
  }

  GResolver* resolver = g_resolver_get_default();
  GError* error = nullptr;
  GList* resolved =
      g_resolver_lookup_by_name(resolver, server.c_str(), nullptr, &error);

  for (GList* item = resolved;
       item != nullptr && addresses.size() < kMaxAddresses; item = item->next) {
    auto* address = G_INET_ADDRESS(item->data);
    gchar* numeric_address = g_inet_address_to_string(address);
    if (numeric_address == nullptr) {
      continue;
    }

    if (std::find(addresses.begin(), addresses.end(), numeric_address) ==
        addresses.end()) {
      addresses.emplace_back(numeric_address);
    }
    g_free(numeric_address);
  }

  if (resolved != nullptr) {
    g_resolver_free_addresses(resolved);
  }
  g_object_unref(resolver);

  if (error != nullptr) {
    LOG_ERROR("Failed to resolve TURN server [{}]: {}", server, error->message);
    g_error_free(error);
  }

  // A proxy fake-IP answer is only usable by traffic that enters the TUN: TURN
  // relay sockets (bound to the wildcard address) still pass, but the STUN
  // binding sent from a host candidate is never answered, so that socket never
  // gets a correct server-reflexive candidate and no peer can reach it.
  const auto fake = std::stable_partition(
      addresses.begin(), addresses.end(),
      [](const std::string& address) { return !IsProxyFakeIpv4(address); });
  if (fake != addresses.end()) {
    if (fake != addresses.begin()) {
      // A usable answer exists; drop the ones behind the TUN.
      addresses.erase(fake, addresses.end());
    } else {
      auto direct = CachedResolveOutsideProxyTun(server);
      if (!direct.empty()) return direct;
      LOG_WARN(
          "ICE server [{}] only resolves to proxy fake-IP [{}]; STUN from host "
          "candidates will not be answered",
          server, addresses.front());
    }
  }

  return addresses;
}

// libnice resolves its "stun-servers" list with the same system resolver.
// Hand it numeric addresses so the binding request leaves the host
// candidate's socket toward a server that can answer.
inline std::vector<StunEndpoint> ResolveStunEndpoints(
    const IceServerConfiguration& config) {
  std::map<std::string, std::vector<std::string>> hosts;
  std::vector<std::pair<StunEndpoint, std::vector<std::string>>> entries;
  for (const auto& server : config.servers) {
    if (server.turn) continue;
    auto [host, inserted] = hosts.try_emplace(server.host);
    if (inserted) host->second = ResolveIceServerAddresses(server.host);
    if (!host->second.empty())
      entries.emplace_back(StunEndpoint{server.host, server.port}, host->second);
  }
  auto endpoints = InterleaveResolved<StunEndpoint, 8>(entries);
  DropRepeatedEndpoints(endpoints);
  // A fake address is reachable only through the proxy core, never from a
  // host candidate's socket, so a binding request sent there just times out.
  endpoints.erase(
      std::remove_if(endpoints.begin(), endpoints.end(),
                     [](const StunEndpoint& endpoint) {
                       return IsProxyFakeIpv4(endpoint.host);
                     }),
      endpoints.end());
  return endpoints;
}

inline std::vector<IceServerEndpoint> ResolveTurnServerEndpoints(
    const IceServerConfiguration& config, MiniRtcTurnMode mode) {
  std::map<std::string, std::vector<std::string>> hosts;
  std::vector<std::pair<IceServerEndpoint, std::vector<std::string>>> entries;
  for (const auto& server : config.servers) {
    if (!config.Fresh()) return {};
    if (!IceTurnTransportAllowed(server, mode)) continue;
    auto [host, inserted] = hosts.try_emplace(server.host);
    if (inserted) host->second = ResolveIceServerAddresses(server.host);
    if (!host->second.empty()) entries.emplace_back(server, host->second);
  }
  if (!config.Fresh()) return {};
  // UDP and TCP each occupy one of libnice's eight TURN slots.
  return InterleaveResolved<IceServerEndpoint, kMaxTurnEndpoints>(entries);
}

}  // namespace minirtc
#endif
