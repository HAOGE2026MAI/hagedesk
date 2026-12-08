/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-08
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _ICE_DNS_H_
#define _ICE_DNS_H_

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace minirtc {

// RFC 2544 benchmark range (198.18.0.0/15). Proxy TUN stacks in "fake-ip"
// mode (Clash, Mihomo, sing-box) answer every name from it. Such an address is
// only reachable through the TUN, which a UDP socket bound to a physical
// interface never enters on Windows.
inline bool IsProxyFakeIpv4(const std::string& ip) {
  unsigned octets[4] = {};
  size_t at = 0;
  for (int index = 0; index < 4; ++index) {
    const size_t start = at;
    unsigned value = 0;
    while (at < ip.size() && ip[at] >= '0' && ip[at] <= '9') {
      value = value * 10 + unsigned(ip[at++] - '0');
      if (value > 255) return false;
    }
    if (at == start || at - start > 3) return false;
    octets[index] = value;
    if (index != 3 && (at == ip.size() || ip[at++] != '.')) return false;
  }
  return at == ip.size() && octets[0] == 198 &&
         (octets[1] == 18 || octets[1] == 19);
}

// One IN A question with recursion desired; empty for a name that cannot be a
// hostname.
inline std::vector<uint8_t> BuildDnsAQuery(const std::string& name,
                                           uint16_t id) {
  std::vector<uint8_t> query;
  if (name.empty() || name.size() > 253) return query;
  const auto push16 = [&](uint16_t value) {
    query.push_back(static_cast<uint8_t>(value >> 8));
    query.push_back(static_cast<uint8_t>(value));
  };
  push16(id);
  push16(0x0100);
  push16(1);
  push16(0);
  push16(0);
  push16(0);
  size_t start = 0;
  for (;;) {
    const size_t dot = name.find('.', start);
    const size_t end = dot == std::string::npos ? name.size() : dot;
    const size_t length = end - start;
    if (!length || length > 63) return {};
    for (size_t i = start; i < end; ++i) {
      const char c = name[i];
      if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
          !(c >= '0' && c <= '9') && c != '-')
        return {};
    }
    query.push_back(static_cast<uint8_t>(length));
    query.insert(query.end(), name.begin() + start, name.begin() + end);
    start = end + 1;
    if (dot == std::string::npos) break;
  }
  query.push_back(0);
  push16(1);  // A
  push16(1);  // IN
  return query;
}

// Offset just past a possibly compressed name, or 0 when malformed. Only the
// length is needed, so a pointer ends the name and is never followed.
inline size_t SkipDnsName(const uint8_t* data, size_t size, size_t pos) {
  for (;;) {
    if (pos >= size) return 0;
    const uint8_t length = data[pos];
    if ((length & 0xC0) == 0xC0) return pos + 2 <= size ? pos + 2 : 0;
    if (length & 0xC0) return 0;
    if (!length) return pos + 1;
    pos += size_t(length) + 1;
  }
}

// A records of the response to `id`. Anything else yields no answers.
inline std::vector<std::string> ParseDnsAAnswers(const uint8_t* data,
                                                 size_t size, uint16_t id) {
  std::vector<std::string> answers;
  const auto u16 = [&](size_t at) {
    return static_cast<uint16_t>((uint16_t(data[at]) << 8) | data[at + 1]);
  };
  if (!data || size < 12 || u16(0) != id || !(data[2] & 0x80) ||
      (data[3] & 0x0F))
    return answers;
  size_t pos = SkipDnsName(data, size, 12);
  if (!pos || pos + 4 > size) return answers;
  pos += 4;
  const size_t count = u16(6);
  for (size_t i = 0; i < count && i < 64; ++i) {
    pos = SkipDnsName(data, size, pos);
    if (!pos || pos + 10 > size) break;
    const uint16_t type = u16(pos), klass = u16(pos + 2);
    const uint16_t length = u16(pos + 8);
    pos += 10;
    if (pos + length > size) break;
    if (type == 1 && klass == 1 && length == 4) {
      answers.push_back(std::to_string(data[pos]) + "." +
                        std::to_string(data[pos + 1]) + "." +
                        std::to_string(data[pos + 2]) + "." +
                        std::to_string(data[pos + 3]));
    }
    pos += length;
  }
  return answers;
}

// Give every configured URL its first resolved address before adding DNS
// alternatives. Endpoints need an assignable `host`.
template <typename Endpoint, size_t kMaxEndpoints>
inline std::vector<Endpoint> InterleaveResolved(
    const std::vector<std::pair<Endpoint, std::vector<std::string>>>& entries) {
  std::vector<Endpoint> result;
  for (size_t address = 0; address < 4 && result.size() < kMaxEndpoints;
       ++address) {
    for (const auto& [endpoint, addresses] : entries) {
      if (address >= addresses.size()) continue;
      auto server = endpoint;
      server.host = addresses[address];
      result.push_back(std::move(server));
      if (result.size() == kMaxEndpoints) break;
    }
  }
  return result;
}

// Removes endpoints whose host and port repeat an earlier one's, keeping the
// order. One STUN server advertised twice, by IP and by name, is asked once.
template <typename Endpoint>
inline void DropRepeatedEndpoints(std::vector<Endpoint>& endpoints) {
  std::vector<Endpoint> kept;
  for (auto& endpoint : endpoints) {
    if (std::none_of(kept.begin(), kept.end(), [&endpoint](const Endpoint& other) {
          return other.host == endpoint.host && other.port == endpoint.port;
        })) {
      kept.push_back(std::move(endpoint));
    }
  }
  endpoints = std::move(kept);
}
}  // namespace minirtc

#endif
