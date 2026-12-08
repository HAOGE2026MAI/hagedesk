#include "wol_sender.h"

#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "rd_log.h"

namespace hagedesk {
using crossdesk::get_logger;
namespace {

bool ParseMacAddress(const std::string& text, std::array<uint8_t, 6>& mac) {
  std::string hex;
  hex.reserve(12);
  for (unsigned char c : text) {
    if (std::isxdigit(c)) {
      hex.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  if (hex.size() != 12) return false;
  auto val = [](char c) -> uint8_t {
    return static_cast<uint8_t>(c <= '9' ? (c - '0') : (c - 'a' + 10));
  };
  for (size_t i = 0; i < 6; ++i) {
    mac[i] = static_cast<uint8_t>((val(hex[2 * i]) << 4) | val(hex[2 * i + 1]));
  }
  return true;
}

}  // namespace

bool SendWakeOnLanMagicPacket(const std::string& mac_address) {
  std::array<uint8_t, 6> mac{};
  if (!ParseMacAddress(mac_address, mac)) {
    LOG_WARN("WOL: invalid MAC address '{}'", mac_address);
    return false;
  }

  std::array<uint8_t, 102> packet{};
  packet.fill(0xFF);
  for (size_t i = 0; i < 16; ++i) {
    std::memcpy(packet.data() + 6 + i * 6, mac.data(), 6);
  }

#ifdef _WIN32
  WSADATA wsa{};
  const bool wsa_ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
  SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock == INVALID_SOCKET) {
    if (wsa_ok) WSACleanup();
    return false;
  }
  BOOL broadcast = TRUE;
  setsockopt(sock, SOL_SOCKET, SO_BROADCAST,
             reinterpret_cast<const char*>(&broadcast), sizeof(broadcast));
#else
  int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) return false;
  int broadcast = 1;
  setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(9);
  addr.sin_addr.s_addr = INADDR_BROADCAST;

  const auto sent = sendto(sock, reinterpret_cast<const char*>(packet.data()),
                           static_cast<int>(packet.size()), 0,
                           reinterpret_cast<const sockaddr*>(&addr),
                           sizeof(addr));
#ifdef _WIN32
  closesocket(sock);
  if (wsa_ok) WSACleanup();
#else
  close(sock);
#endif
  if (sent == static_cast<int>(packet.size())) {
    LOG_INFO("WOL Magic Packet broadcast sent to {}", mac_address);
    return true;
  }
  return false;
}

int SendWakeOnLanBatch(const std::vector<std::string>& mac_addresses) {
  int count = 0;
  for (const auto& mac : mac_addresses) {
    if (SendWakeOnLanMagicPacket(mac)) ++count;
  }
  return count;
}

}  // namespace hagedesk
