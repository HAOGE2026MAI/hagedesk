#include "hub_client.h"

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <memory>

#include "rd_log.h"

namespace hagedesk {
using crossdesk::get_logger;
namespace {

using json = nlohmann::json;

std::string HexEncode(const unsigned char* data, size_t len) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out.push_back(kHex[data[i] >> 4]);
    out.push_back(kHex[data[i] & 0x0F]);
  }
  return out;
}

std::optional<std::vector<uint8_t>> HexDecode(const std::string& hex) {
  if (hex.size() % 2 != 0) return std::nullopt;
  std::vector<uint8_t> out(hex.size() / 2);
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < out.size(); ++i) {
    const int hi = nibble(hex[2 * i]);
    const int lo = nibble(hex[2 * i + 1]);
    if (hi < 0 || lo < 0) return std::nullopt;
    out[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return out;
}

bool DeriveVaultKey(const std::string& account_secret,
                    const std::string& device_id,
                    std::array<uint8_t, 32>& key_out) {
  const std::string salt = "hagedesk-vault-v1:" + device_id;
  return PKCS5_PBKDF2_HMAC(account_secret.c_str(),
                           static_cast<int>(account_secret.size()),
                           reinterpret_cast<const unsigned char*>(salt.data()),
                           static_cast<int>(salt.size()), 100000, EVP_sha256(),
                           static_cast<int>(key_out.size()), key_out.data()) == 1;
}

std::string UrlEncodePathSegment(const std::string& input) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(input.size());
  for (unsigned char c : input) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
        c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

std::string ExtractUrlHost(const std::string& url) {
  std::string s = url;
  const auto scheme_pos = s.find("://");
  if (scheme_pos != std::string::npos) s = s.substr(scheme_pos + 3);
  const auto slash = s.find('/');
  if (slash != std::string::npos) s = s.substr(0, slash);
  if (!s.empty() && s.front() == '[') {
    const auto end_bracket = s.find(']');
    if (end_bracket != std::string::npos) return s.substr(1, end_bracket - 1);
  }
  const auto colon = s.rfind(':');
  if (colon != std::string::npos) s = s.substr(0, colon);
  return s;
}

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
bool ComputeLeafSpkiSha256(X509* cert, std::array<uint8_t, 32>& out) {
  if (!cert) return false;
  X509_PUBKEY* pubkey = X509_get_X509_PUBKEY(cert);
  if (!pubkey) return false;
  unsigned char* der = nullptr;
  const int der_len = i2d_X509_PUBKEY(pubkey, &der);
  if (der_len <= 0 || !der) return false;
  unsigned int md_len = 0;
  const bool ok =
      EVP_Digest(der, static_cast<size_t>(der_len), out.data(), &md_len,
                 EVP_sha256(), nullptr) == 1 &&
      md_len == out.size();
  OPENSSL_free(der);
  return ok;
}

bool VerifyCertMatchesHost(X509* cert, const std::string& host) {
  if (!cert || host.empty()) return false;
  if (X509_check_ip_asc(cert, host.c_str(), 0) == 1) return true;
  return X509_check_host(cert, host.c_str(), host.size(), 0, nullptr) == 1;
}

bool VerifyCertNotExpired(X509* cert) {
  if (!cert) return false;
  const ASN1_TIME* nb = X509_get0_notBefore(cert);
  const ASN1_TIME* na = X509_get0_notAfter(cert);
  if (!nb || !na) return false;
  return X509_cmp_current_time(nb) < 0 && X509_cmp_current_time(na) > 0;
}
#endif

void ConfigureClient(httplib::Client& cli, const std::string& hub_url,
                     const std::string& ca_pem, const std::string& pin_hex) {
  cli.set_connection_timeout(6);
  cli.set_read_timeout(10);
  cli.set_write_timeout(10);
  cli.set_follow_location(false);
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
  if (!ca_pem.empty()) {
    cli.load_ca_cert_store(ca_pem.data(), ca_pem.size());
  }
  // Keep server certificate verification ENABLED at all times. When an SPKI
  // SHA-256 pin is configured, verify certificate validity window, hostname/IP
  // SAN match, and constant-time leaf SPKI SHA-256 hash.
  if (!pin_hex.empty()) {
    const auto expected_pin = HexDecode(pin_hex);
    const std::string expected_host = ExtractUrlHost(hub_url);
    const bool require_ca_chain = !ca_pem.empty();
    cli.set_server_certificate_verifier(
        [expected_pin, expected_host, require_ca_chain](SSL* ssl)
            -> httplib::SSLVerifierResponse {
          if (!ssl || !expected_pin || expected_pin->size() != 32) {
            return httplib::SSLVerifierResponse::CertificateRejected;
          }
          std::unique_ptr<X509, decltype(&X509_free)> cert(
              SSL_get1_peer_certificate(ssl), X509_free);
          if (!cert) {
            return httplib::SSLVerifierResponse::CertificateRejected;
          }
          if (!VerifyCertNotExpired(cert.get())) {
            LOG_WARN("HubClient TLS rejected: certificate expired or not yet valid");
            return httplib::SSLVerifierResponse::CertificateRejected;
          }
          if (!VerifyCertMatchesHost(cert.get(), expected_host)) {
            LOG_WARN("HubClient TLS rejected: certificate host mismatch for '{}'",
                     expected_host);
            return httplib::SSLVerifierResponse::CertificateRejected;
          }
          std::array<uint8_t, 32> actual_pin{};
          if (!ComputeLeafSpkiSha256(cert.get(), actual_pin) ||
              CRYPTO_memcmp(actual_pin.data(), expected_pin->data(), 32) != 0) {
            LOG_WARN("HubClient TLS rejected: SPKI SHA-256 pin mismatch for '{}'",
                     expected_host);
            return httplib::SSLVerifierResponse::CertificateRejected;
          }
          // If a custom CA was also supplied, let OpenSSL verify the chain too.
          return require_ca_chain
                     ? httplib::SSLVerifierResponse::NoDecisionMade
                     : httplib::SSLVerifierResponse::CertificateAccepted;
        });
  }
#else
  (void)hub_url;
  (void)ca_pem;
  (void)pin_hex;
#endif
}

httplib::Headers AuthHeaders(const std::string& token) {
  httplib::Headers h;
  if (!token.empty()) {
    h.emplace("Authorization", "Bearer " + token);
  }
  return h;
}

HubDevice ParseDevice(const json& d) {
  HubDevice out;
  out.device_id = d.value("device_id", std::string());
  out.machine_id = d.value("machine_id", std::string());
  out.alias = d.value("alias", std::string());
  out.group_name = d.value("group_name", std::string());
  out.is_favorite = d.value("is_favorite", false);
  out.os_type = d.value("os_type", std::string());
  out.os_version = d.value("os_version", std::string());
  out.gpu_name = d.value("gpu_name", std::string());
  out.thumbnail_url = d.value("thumbnail_url", std::string());
  out.encrypted_password = d.value("encrypted_password", std::string());
  out.online = d.value("online", false);
  out.last_seen_at = d.value("last_seen_at", int64_t{0});
  if (d.contains("lan_ips") && d["lan_ips"].is_array()) {
    for (const auto& ip : d["lan_ips"]) {
      if (ip.is_string()) out.lan_ips.push_back(ip.get<std::string>());
    }
  }
  if (d.contains("mac_addrs") && d["mac_addrs"].is_array()) {
    for (const auto& mac : d["mac_addrs"]) {
      if (mac.is_string()) out.mac_addrs.push_back(mac.get<std::string>());
    }
  }
  if (d.contains("quick_apps") && d["quick_apps"].is_array()) {
    for (const auto& qa : d["quick_apps"]) {
      if (qa.is_object()) {
        out.quick_apps.push_back({qa.value("name", std::string()),
                                  qa.value("command", std::string()),
                                  qa.value("icon", std::string())});
      }
    }
  }
  return out;
}

std::string ExtractError(const httplib::Result& res) {
  if (!res) {
    const std::string detail = httplib::to_string(res.error());
    LOG_WARN("HubClient HTTP error: code={} ({})",
             static_cast<int>(res.error()), detail);
    return "无法连接 Hub 服务器 (" + detail + ")";
  }
  const auto j = json::parse(res->body, nullptr, false);
  if (j.is_object() && j.contains("error") && j["error"].is_string()) {
    return j["error"].get<std::string>();
  }
  return "HTTP " + std::to_string(res->status);
}

}  // namespace

HubClient::HubClient(std::string hub_url, std::string custom_ca_pem,
                     std::string leaf_spki_pin_hex)
    : hub_url_(std::move(hub_url)),
      custom_ca_pem_(std::move(custom_ca_pem)),
      leaf_spki_pin_hex_(std::move(leaf_spki_pin_hex)) {}

void HubClient::SetEndpoint(std::string hub_url, std::string custom_ca_pem,
                            std::string leaf_spki_pin_hex) {
  hub_url_ = std::move(hub_url);
  custom_ca_pem_ = std::move(custom_ca_pem);
  leaf_spki_pin_hex_ = std::move(leaf_spki_pin_hex);
}

void HubClient::SetAccessToken(std::string token) {
  access_token_ = std::move(token);
}

bool HubClient::ParseHostPort(std::string* scheme, std::string* host,
                              int* port) const {
  if (hub_url_.empty()) return false;
  std::string s = hub_url_;
  const auto pos = s.find("://");
  if (pos != std::string::npos) {
    *scheme = s.substr(0, pos);
    s = s.substr(pos + 3);
  } else {
    *scheme = "https";
  }
  const auto slash = s.find('/');
  if (slash != std::string::npos) s = s.substr(0, slash);
  const auto colon = s.rfind(':');
  if (colon != std::string::npos) {
    *host = s.substr(0, colon);
    try {
      *port = std::stoi(s.substr(colon + 1));
    } catch (...) {
      return false;
    }
  } else {
    *host = s;
    *port = (*scheme == "http") ? 80 : 443;
  }
  return !host->empty() && *port > 0;
}

std::optional<AuthSession> HubClient::Login(const std::string& username,
                                            const std::string& password,
                                            std::string* error_out) {
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  const json body = {{"username", username}, {"password", password}};
  auto res = cli.Post("/api/v1/auth/login", body.dump(), "application/json");
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return std::nullopt;
  }
  const auto j = json::parse(res->body, nullptr, false);
  if (!j.is_object() || !j.contains("access_token")) return std::nullopt;
  AuthSession sess;
  sess.access_token = j.value("access_token", std::string());
  sess.refresh_token = j.value("refresh_token", std::string());
  if (j.contains("user") && j["user"].is_object()) {
    sess.user_id = j["user"].value("id", int64_t{0});
    sess.username = j["user"].value("username", std::string());
    sess.role = j["user"].value("role", std::string());
  }
  access_token_ = sess.access_token;
  return sess;
}

std::optional<AuthSession> HubClient::Register(const std::string& username,
                                               const std::string& password,
                                               const std::string& invite_code,
                                               std::string* error_out) {
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  const json body = {{"username", username},
                     {"password", password},
                     {"invite_code", invite_code}};
  auto res = cli.Post("/api/v1/auth/register", body.dump(), "application/json");
  if (!res || (res->status != 200 && res->status != 201)) {
    if (error_out) *error_out = ExtractError(res);
    return std::nullopt;
  }
  const auto j = json::parse(res->body, nullptr, false);
  if (!j.is_object() || !j.contains("access_token")) return std::nullopt;
  AuthSession sess;
  sess.access_token = j.value("access_token", std::string());
  sess.refresh_token = j.value("refresh_token", std::string());
  if (j.contains("user") && j["user"].is_object()) {
    sess.user_id = j["user"].value("id", int64_t{0});
    sess.username = j["user"].value("username", std::string());
    sess.role = j["user"].value("role", std::string());
  }
  access_token_ = sess.access_token;
  return sess;
}

std::optional<AuthSession> HubClient::RefreshSession(
    const std::string& refresh_token, std::string* error_out) {
  if (refresh_token.empty()) {
    if (error_out) *error_out = "missing refresh_token";
    return std::nullopt;
  }
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  const json body = {{"refresh_token", refresh_token}};
  auto res = cli.Post("/api/v1/auth/refresh", body.dump(), "application/json");
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return std::nullopt;
  }
  const auto j = json::parse(res->body, nullptr, false);
  if (!j.is_object() || !j.contains("access_token")) return std::nullopt;
  AuthSession sess;
  sess.access_token = j.value("access_token", std::string());
  sess.refresh_token = j.value("refresh_token", std::string());
  if (j.contains("user") && j["user"].is_object()) {
    sess.user_id = j["user"].value("id", int64_t{0});
    sess.username = j["user"].value("username", std::string());
    sess.role = j["user"].value("role", std::string());
  }
  access_token_ = sess.access_token;
  return sess;
}

bool HubClient::Logout(const std::string& refresh_token,
                       std::string* error_out) {
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  const json body = {{"refresh_token", refresh_token}};
  auto res = cli.Post("/api/v1/auth/logout", AuthHeaders(access_token_),
                      body.dump(), "application/json");
  access_token_.clear();
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return false;
  }
  return true;
}

std::vector<HubDevice> HubClient::ListDevices(
    std::string* error_out, const std::string& exclude_machine_id,
    const std::string& exclude_device_id) {
  std::vector<HubDevice> devices;
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  std::string path = "/api/v1/devices";
  std::string sep = "?";
  if (!exclude_machine_id.empty()) {
    path += sep + "exclude_machine_id=" + UrlEncodePathSegment(exclude_machine_id);
    sep = "&";
  }
  if (!exclude_device_id.empty()) {
    path += sep + "exclude_device_id=" + UrlEncodePathSegment(exclude_device_id);
  }
  auto res = cli.Get(path, AuthHeaders(access_token_));
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return devices;
  }
  const auto j = json::parse(res->body, nullptr, false);
  if (j.is_object() && j.contains("devices") && j["devices"].is_array()) {
    for (const auto& item : j["devices"]) {
      if (item.is_object()) devices.push_back(ParseDevice(item));
    }
  }
  return devices;
}

bool HubClient::RegisterDevice(const HubDevice& device,
                               const std::string& pubkey_hex,
                               const std::string& bind_code,
                               std::string* error_out,
                               bool explicit_opt_in,
                               bool* excluded_out) {
  if (excluded_out) *excluded_out = false;
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  json quick = json::array();
  for (const auto& qa : device.quick_apps) {
    quick.push_back({{"name", qa.name}, {"command", qa.command}, {"icon", qa.icon}});
  }
  std::string effective_pubkey = pubkey_hex;
  if (effective_pubkey.empty()) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    const std::string seed = "hagedesk-dev-key:" + device.device_id;
    if (EVP_Digest(seed.data(), seed.size(), digest, &len, EVP_sha256(),
                   nullptr) == 1) {
      effective_pubkey = HexEncode(digest, len);
    } else {
      effective_pubkey = std::string(64, 'a');
    }
  }
  json body = {
      {"device_id", device.device_id},
      {"pubkey_ed25519", effective_pubkey},
      {"machine_id", device.machine_id},
      {"alias", device.alias},
      {"os_type", device.os_type},
      {"os_version", device.os_version},
      {"gpu_name", device.gpu_name},
      {"lan_ips", device.lan_ips},
      {"mac_addrs", device.mac_addrs},
      {"quick_apps", quick},
      {"encrypted_password", device.encrypted_password},
      {"bind_code", bind_code},
      {"explicit", explicit_opt_in},
  };
  auto res = cli.Post("/api/v1/devices/register", AuthHeaders(access_token_),
                      body.dump(), "application/json");
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return false;
  }
  if (excluded_out) {
    auto j = json::parse(res->body, nullptr, false);
    if (!j.is_discarded() && j.is_object()) {
      *excluded_out = j.value("excluded", false);
    }
  }
  return true;
}

bool HubClient::DeleteDevice(const std::string& device_id,
                             std::string* error_out) {
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  auto res = cli.Delete("/api/v1/devices/" + UrlEncodePathSegment(device_id),
                        AuthHeaders(access_token_));
  if (!res) {
    if (error_out) *error_out = ExtractError(res);
    return false;
  }
  if (res->status == 200 || res->status == 404) {
    return true;
  }
  if (error_out) *error_out = ExtractError(res);
  return false;
}

std::optional<std::string> HubClient::CreateBindCode(std::string* error_out) {
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  auto res = cli.Post("/api/v1/codes/bind", AuthHeaders(access_token_), "{}",
                      "application/json");
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return std::nullopt;
  }
  const auto j = json::parse(res->body, nullptr, false);
  if (j.is_object() && j.contains("bind_code") && j["bind_code"].is_string()) {
    return j["bind_code"].get<std::string>();
  }
  return std::nullopt;
}

std::optional<std::string> HubClient::CreateAssistCode(
    const std::string& device_id, const std::string& ephemeral_password,
    uint32_t permissions_mask, int ttl_minutes, std::string* error_out) {
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  const json body = {{"device_id", device_id},
                     {"ephemeral_password", ephemeral_password},
                     {"permissions_mask", permissions_mask},
                     {"ttl_minutes", ttl_minutes}};
  auto res = cli.Post("/api/v1/codes/assist", AuthHeaders(access_token_),
                      body.dump(), "application/json");
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return std::nullopt;
  }
  const auto j = json::parse(res->body, nullptr, false);
  if (j.is_object() && j.contains("assist_code") && j["assist_code"].is_string()) {
    return j["assist_code"].get<std::string>();
  }
  return std::nullopt;
}

std::optional<AssistRedeemResult> HubClient::RedeemAssistCode(
    const std::string& code, std::string* error_out) {
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  const json body = {{"code", code}};
  auto res = cli.Post("/api/v1/codes/redeem", body.dump(), "application/json");
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return std::nullopt;
  }
  const auto j = json::parse(res->body, nullptr, false);
  if (!j.is_object() || j.value("kind", std::string()) != "assist") {
    if (error_out) *error_out = "无效的协助码";
    return std::nullopt;
  }
  AssistRedeemResult out;
  out.target_device_id = j.value("target_device_id", std::string());
  out.signal_host = j.value("signal_host", std::string());
  out.signal_port = j.value("signal_port", 9099);
  out.ephemeral_password = j.value("ephemeral_password", std::string());
  out.permissions_mask = j.value("permissions_mask", uint32_t{0xFF});
  out.online = j.value("online", false);
  return out;
}

bool HubClient::UpdateDeviceMeta(
    const std::string& device_id, const std::optional<std::string>& alias,
    const std::optional<bool>& is_favorite,
    const std::optional<std::vector<QuickAppEntry>>& apps,
    std::string* error_out) {
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  json body = json::object();
  if (alias) body["alias"] = *alias;
  if (is_favorite) body["is_favorite"] = *is_favorite;
  if (apps) {
    json arr = json::array();
    for (const auto& a : *apps) {
      arr.push_back({{"name", a.name}, {"command", a.command}, {"icon", a.icon}});
    }
    body["quick_apps"] = arr;
  }
  auto res = cli.Patch("/api/v1/devices/" + UrlEncodePathSegment(device_id),
                       AuthHeaders(access_token_), body.dump(),
                       "application/json");
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return false;
  }
  return true;
}

bool HubClient::TriggerWol(const std::string& device_id,
                           std::string* error_out) {
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  auto res = cli.Post(
      "/api/v1/devices/" + UrlEncodePathSegment(device_id) + "/wol",
      AuthHeaders(access_token_), "{}", "application/json");
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return false;
  }
  return true;
}

bool HubClient::UploadDeviceWallpaper(
    const std::string& device_id, const std::vector<unsigned char>& jpeg_bytes,
    std::string* error_out) {
  if (device_id.empty() || jpeg_bytes.empty() ||
      jpeg_bytes.size() > 512 * 1024) {
    return false;
  }
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  const std::string payload(reinterpret_cast<const char*>(jpeg_bytes.data()),
                            jpeg_bytes.size());
  auto res = cli.Post(
      "/api/v1/devices/" + UrlEncodePathSegment(device_id) + "/thumbnail",
      AuthHeaders(access_token_), payload, "image/jpeg");
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return false;
  }
  return true;
}

std::optional<std::vector<unsigned char>> HubClient::DownloadDeviceWallpaper(
    const std::string& device_id, std::string* error_out) {
  if (device_id.empty()) return std::nullopt;
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  auto res = cli.Get(
      "/api/v1/devices/" + UrlEncodePathSegment(device_id) + "/thumbnail",
      AuthHeaders(access_token_));
  if (!res || res->status != 200 || res->body.empty()) {
    if (error_out) *error_out = ExtractError(res);
    return std::nullopt;
  }
  return std::vector<unsigned char>(res->body.begin(), res->body.end());
}

std::string HubClient::FetchGpuBlacklistJson(std::string* error_out) {
  httplib::Client cli(hub_url_);
  ConfigureClient(cli, hub_url_, custom_ca_pem_, leaf_spki_pin_hex_);
  auto res = cli.Get("/api/v1/client/gpu-blacklist");
  if (!res || res->status != 200) {
    if (error_out) *error_out = ExtractError(res);
    return {};
  }
  return res->body;
}

std::string HubClient::EncryptVaultPassword(const std::string& account_secret,
                                            const std::string& device_id,
                                            const std::string& plaintext) {
  if (account_secret.empty() || plaintext.empty()) return {};
  std::array<uint8_t, 32> key{};
  if (!DeriveVaultKey(account_secret, device_id, key)) return {};
  std::array<uint8_t, 12> iv{};
  if (RAND_bytes(iv.data(), static_cast<int>(iv.size())) != 1) return {};

  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(
      EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  if (!ctx) return {};
  std::vector<uint8_t> ct(plaintext.size() + 16);
  int len = 0, total = 0;
  std::array<uint8_t, 16> tag{};
  if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, key.data(),
                         iv.data()) != 1 ||
      EVP_EncryptUpdate(ctx.get(), ct.data(), &len,
                        reinterpret_cast<const unsigned char*>(plaintext.data()),
                        static_cast<int>(plaintext.size())) != 1) {
    return {};
  }
  total = len;
  if (EVP_EncryptFinal_ex(ctx.get(), ct.data() + total, &len) != 1) return {};
  total += len;
  ct.resize(static_cast<size_t>(total));
  if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG,
                          static_cast<int>(tag.size()), tag.data()) != 1) {
    return {};
  }
  return "e2e:v1:" + HexEncode(iv.data(), iv.size()) + ":" +
         HexEncode(ct.data(), ct.size()) + ":" +
         HexEncode(tag.data(), tag.size());
}

std::optional<std::string> HubClient::DecryptVaultPassword(
    const std::string& account_secret, const std::string& device_id,
    const std::string& ciphertext) {
  constexpr const char* kPrefix = "e2e:v1:";
  if (ciphertext.rfind(kPrefix, 0) != 0) return std::nullopt;
  const std::string rest = ciphertext.substr(std::strlen(kPrefix));
  const auto p1 = rest.find(':');
  const auto p2 = (p1 == std::string::npos) ? std::string::npos : rest.find(':', p1 + 1);
  if (p1 == std::string::npos || p2 == std::string::npos) return std::nullopt;
  auto iv = HexDecode(rest.substr(0, p1));
  auto ct = HexDecode(rest.substr(p1 + 1, p2 - p1 - 1));
  auto tag = HexDecode(rest.substr(p2 + 1));
  if (!iv || iv->size() != 12 || !ct || !tag || tag->size() != 16) {
    return std::nullopt;
  }
  std::array<uint8_t, 32> key{};
  if (!DeriveVaultKey(account_secret, device_id, key)) return std::nullopt;

  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(
      EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  if (!ctx) return std::nullopt;
  std::string pt(ct->size(), '\0');
  int len = 0, total = 0;
  if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, key.data(),
                         iv->data()) != 1 ||
      EVP_DecryptUpdate(ctx.get(), reinterpret_cast<unsigned char*>(pt.data()),
                        &len, ct->data(), static_cast<int>(ct->size())) != 1) {
    return std::nullopt;
  }
  total = len;
  if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG,
                          static_cast<int>(tag->size()), tag->data()) != 1 ||
      EVP_DecryptFinal_ex(ctx.get(),
                          reinterpret_cast<unsigned char*>(pt.data()) + total,
                          &len) != 1) {
    return std::nullopt;
  }
  pt.resize(static_cast<size_t>(total + len));
  return pt;
}

}  // namespace hagedesk
