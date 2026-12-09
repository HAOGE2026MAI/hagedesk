#ifndef _HAGEDESK_HUB_CLIENT_H_
#define _HAGEDESK_HUB_CLIENT_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace hagedesk {

struct QuickAppEntry {
  std::string name;
  std::string command;
  std::string icon;
};

struct HubDevice {
  std::string device_id;
  std::string machine_id;
  std::string alias;
  std::string group_name;
  bool is_favorite = false;
  std::string os_type;
  std::string os_version;
  std::string gpu_name;
  std::vector<std::string> lan_ips;
  std::vector<std::string> mac_addrs;
  std::vector<QuickAppEntry> quick_apps;
  std::string thumbnail_url;
  std::string encrypted_password;
  bool online = false;
  int64_t last_seen_at = 0;
};

struct AssistRedeemResult {
  std::string target_device_id;
  std::string signal_host;
  int signal_port = 9099;
  std::string ephemeral_password;
  uint32_t permissions_mask = 0xFF;
  bool online = false;
};

struct AuthSession {
  int64_t user_id = 0;
  std::string username;
  std::string role;
  std::string access_token;
  std::string refresh_token;
};

class HubClient {
 public:
  HubClient(std::string hub_url, std::string custom_ca_pem = {},
            std::string leaf_spki_pin_hex = {});

  void SetEndpoint(std::string hub_url, std::string custom_ca_pem = {},
                   std::string leaf_spki_pin_hex = {});
  void SetAccessToken(std::string token);

  std::optional<AuthSession> Login(const std::string& username,
                                   const std::string& password,
                                   std::string* error_out = nullptr);
  std::optional<AuthSession> Register(const std::string& username,
                                      const std::string& password,
                                      const std::string& invite_code,
                                      std::string* error_out = nullptr);
  std::optional<AuthSession> RefreshSession(const std::string& refresh_token,
                                            std::string* error_out = nullptr);
  bool Logout(const std::string& refresh_token,
              std::string* error_out = nullptr);
  std::vector<HubDevice> ListDevices(std::string* error_out = nullptr,
                                     const std::string& exclude_machine_id = {},
                                     const std::string& exclude_device_id = {});
  bool RegisterDevice(const HubDevice& device, const std::string& pubkey_hex,
                      const std::string& bind_code = {},
                      std::string* error_out = nullptr,
                      bool explicit_opt_in = false,
                      bool* excluded_out = nullptr);
  bool DeleteDevice(const std::string& device_id,
                    std::string* error_out = nullptr);
  std::optional<std::string> CreateBindCode(std::string* error_out = nullptr);
  std::optional<std::string> CreateAssistCode(
      const std::string& device_id, const std::string& ephemeral_password,
      uint32_t permissions_mask = 0xFF, int ttl_minutes = 10,
      std::string* error_out = nullptr);
  std::optional<AssistRedeemResult> RedeemAssistCode(
      const std::string& code, std::string* error_out = nullptr);
  bool UpdateDeviceMeta(const std::string& device_id,
                        const std::optional<std::string>& alias,
                        const std::optional<bool>& is_favorite,
                        const std::optional<std::vector<QuickAppEntry>>& apps,
                        std::string* error_out = nullptr);
  bool TriggerWol(const std::string& device_id,
                  std::string* error_out = nullptr);
  bool UploadDeviceWallpaper(const std::string& device_id,
                             const std::vector<unsigned char>& jpeg_bytes,
                             std::string* error_out = nullptr);
  std::optional<std::vector<unsigned char>> DownloadDeviceWallpaper(
      const std::string& device_id, std::string* error_out = nullptr);
  std::string FetchGpuBlacklistJson(std::string* error_out = nullptr);

  // Client-side E2E vault helpers (PBKDF2-HMAC-SHA256 + AES-256-GCM) so
  // hagedesk-hub stores only ciphertext and never sees plaintext device passwords.
  static std::string EncryptVaultPassword(const std::string& account_secret,
                                          const std::string& device_id,
                                          const std::string& plaintext);
  static std::optional<std::string> DecryptVaultPassword(
      const std::string& account_secret, const std::string& device_id,
      const std::string& ciphertext);

 private:
  bool ParseHostPort(std::string* scheme, std::string* host, int* port) const;
  std::string hub_url_;
  std::string custom_ca_pem_;
  std::string leaf_spki_pin_hex_;
  std::string access_token_;
};

}  // namespace hagedesk

#endif
