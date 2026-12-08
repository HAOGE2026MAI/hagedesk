#ifndef _HAGEDESK_SERVER_BOOTSTRAP_H_
#define _HAGEDESK_SERVER_BOOTSTRAP_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace crossdesk {
class ConfigCenter;
}

namespace hagedesk {

struct ServerProfile {
  int version = 2;
  std::string name;
  std::string signal_host;
  int signal_port = 9099;
  std::string hub_url;
  std::string hub_ws_url;
  std::string turn_host;
  int turn_port = 3478;
  int64_t relay_max_bitrate_bps = 1400000;
  std::string server_pubkey;
  std::string leaf_spki_pin_hex;
  std::string ca_pem;
  std::string invite_code;
};

// Decode and Ed25519-verify a `hagedesk://srv/<token>` string.
// When `expected_pubkey_hex` is non-empty, requires the token's server_pubkey
// to match that trust anchor exactly.
std::optional<ServerProfile> ParseAndVerifyServerToken(
    const std::string& token, std::string* error_out = nullptr,
    const std::string& expected_pubkey_hex = {});

// Inspect adjacent `hagedesk.server.json` sidecar (requiring an explicit
// trusted_pubkey anchor) without mutating signed binaries.
std::optional<ServerProfile> DetectBootstrapProfile(
    const std::filesystem::path& executable_path);

// Apply verified ServerProfile into ConfigCenter and MiniRTC in-memory TLS trust.
bool ApplyServerProfile(crossdesk::ConfigCenter& config,
                        const ServerProfile& profile);

// Short deterministic profile key for isolating local device caches per server.
std::string ComputeServerProfileId(const ServerProfile& profile);

}  // namespace hagedesk

#endif
