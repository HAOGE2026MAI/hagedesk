#include "server_bootstrap.h"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <minirtc.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <vector>

#include "config_center/config_center.h"
#include "rd_log.h"

namespace hagedesk {
using crossdesk::get_logger;
namespace {

constexpr const char* kTokenPrefix = "hagedesk://srv/";

std::string Trim(std::string s) {
  auto not_space = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
  s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
  return s;
}

std::optional<std::vector<uint8_t>> Base64UrlDecode(const std::string& input) {
  std::string b64 = input;
  for (char& c : b64) {
    if (c == '-') c = '+';
    else if (c == '_') c = '/';
  }
  while (b64.size() % 4 != 0) b64.push_back('=');

  std::vector<uint8_t> out((b64.size() / 4) * 3);
  int decoded_len = EVP_DecodeBlock(
      out.data(), reinterpret_cast<const unsigned char*>(b64.data()),
      static_cast<int>(b64.size()));
  if (decoded_len < 0) return std::nullopt;
  size_t padding = 0;
  if (!b64.empty() && b64.back() == '=') ++padding;
  if (b64.size() >= 2 && b64[b64.size() - 2] == '=') ++padding;
  if (static_cast<size_t>(decoded_len) < padding) return std::nullopt;
  out.resize(static_cast<size_t>(decoded_len) - padding);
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

bool VerifyEd25519(const std::string& pub_hex,
                   const std::vector<uint8_t>& payload,
                   const std::string& sig_b64url) {
  auto pub = HexDecode(pub_hex);
  auto sig = Base64UrlDecode(sig_b64url);
  if (!pub || pub->size() != 32 || !sig || sig->size() != 64) return false;

  EVP_PKEY* pkey = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr,
                                               pub->data(), pub->size());
  if (!pkey) return false;
  EVP_MD_CTX* md = EVP_MD_CTX_new();
  bool ok = false;
  if (md &&
      EVP_DigestVerifyInit(md, nullptr, nullptr, nullptr, pkey) == 1 &&
      EVP_DigestVerify(md, sig->data(), sig->size(), payload.data(),
                       payload.size()) == 1) {
    ok = true;
  }
  if (md) EVP_MD_CTX_free(md);
  EVP_PKEY_free(pkey);
  return ok;
}

bool IsLowerOrUpperHex(const std::string& s, size_t expected_len) {
  if (s.size() != expected_len) return false;
  return std::all_of(s.begin(), s.end(), [](unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
  });
}

bool IsSafeHost(const std::string& host) {
  if (host.empty() || host.size() > 253) return false;
  return std::all_of(host.begin(), host.end(), [](unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':' ||
           c == '[' || c == ']';
  });
}

bool IsSafeHttpsUrl(const std::string& url) {
  if (url.rfind("https://", 0) != 0 || url.size() <= 8 || url.size() > 512) {
    return false;
  }
  return std::all_of(url.begin(), url.end(), [](unsigned char c) {
    return c > 32 && c < 127;
  });
}

bool IsValidCaPem(const std::string& pem) {
  if (pem.empty()) return true;
  if (pem.size() > 16384) return false;
  BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
  if (!bio) return false;
  X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  if (!cert) return false;
  X509_free(cert);
  return true;
}

std::string ToLowerAscii(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

}  // namespace

std::optional<ServerProfile> ParseAndVerifyServerToken(
    const std::string& token, std::string* error_out,
    const std::string& expected_pubkey_hex) {
  const std::string trimmed = Trim(token);
  if (trimmed.rfind(kTokenPrefix, 0) != 0) {
    if (error_out) *error_out = "配置口令必须以 hagedesk://srv/ 开头";
    return std::nullopt;
  }
  auto env_bytes = Base64UrlDecode(trimmed.substr(std::strlen(kTokenPrefix)));
  if (!env_bytes) {
    if (error_out) *error_out = "配置口令 Base64 解码失败";
    return std::nullopt;
  }
  const auto env = nlohmann::json::parse(env_bytes->begin(), env_bytes->end(),
                                         nullptr, false);
  if (!env.is_object() || !env.contains("p") || !env.contains("s") ||
      !env["p"].is_string() || !env["s"].is_string()) {
    if (error_out) *error_out = "配置口令信封格式无效";
    return std::nullopt;
  }
  auto raw_payload = Base64UrlDecode(env["p"].get<std::string>());
  if (!raw_payload) {
    if (error_out) *error_out = "配置口令载荷解码失败";
    return std::nullopt;
  }
  const auto j = nlohmann::json::parse(raw_payload->begin(), raw_payload->end(),
                                       nullptr, false);
  if (!j.is_object()) {
    if (error_out) *error_out = "服务器配置 JSON 解析失败";
    return std::nullopt;
  }

  ServerProfile p;
  p.version = j.value("v", 2);
  p.name = j.value("name", std::string("HageDesk"));
  p.signal_host = j.value("signal_host", std::string());
  p.signal_port = j.value("signal_port", 9099);
  p.hub_url = j.value("hub_url", j.value("api_url", std::string()));
  p.hub_ws_url = j.value("hub_ws_url", j.value("wss_url", std::string()));
  p.turn_host = j.value("turn_host", std::string());
  p.turn_port = j.value("turn_port", 3478);
  p.relay_max_bitrate_bps = j.value("relay_max_bitrate_bps", int64_t{1400000});
  p.server_pubkey = ToLowerAscii(j.value("server_pubkey", std::string()));
  p.leaf_spki_pin_hex = ToLowerAscii(j.value("leaf_spki_pin_hex", std::string()));
  p.ca_pem = j.value("ca_pem", std::string());
  p.invite_code = j.value("invite_code", std::string());

  if (!IsSafeHost(p.signal_host) || p.signal_port < 1 || p.signal_port > 65535 ||
      !IsSafeHttpsUrl(p.hub_url) || !IsLowerOrUpperHex(p.server_pubkey, 64)) {
    if (error_out) *error_out = "服务器配置字段无效或缺少必需项（仅支持 HTTPS）";
    return std::nullopt;
  }
  if (!p.leaf_spki_pin_hex.empty() && !IsLowerOrUpperHex(p.leaf_spki_pin_hex, 64)) {
    if (error_out) *error_out = "服务器 SPKI 指纹格式无效";
    return std::nullopt;
  }
  if (!IsValidCaPem(p.ca_pem)) {
    if (error_out) *error_out = "服务器自定义 CA 证书格式无效";
    return std::nullopt;
  }
  if (!expected_pubkey_hex.empty() &&
      p.server_pubkey != ToLowerAscii(expected_pubkey_hex)) {
    if (error_out) *error_out = "服务器公钥与受信任锚点不匹配";
    return std::nullopt;
  }
  if (!VerifyEd25519(p.server_pubkey, *raw_payload, env["s"].get<std::string>())) {
    if (error_out) *error_out = "服务器配置 Ed25519 签名校验失败";
    return std::nullopt;
  }
  return p;
}

std::optional<ServerProfile> DetectBootstrapProfile(
    const std::filesystem::path& executable_path) {
  // Only load an explicit adjacent hagedesk.server.json sidecar that pins
  // `trusted_pubkey` as a trust anchor. Never parse silent tokens from the
  // executable filename (prevents rename-based server/CA hijack).
  std::error_code ec;
  const auto sidecar = executable_path.parent_path() / "hagedesk.server.json";
  if (std::filesystem::is_regular_file(sidecar, ec)) {
    std::ifstream ifs(sidecar);
    if (ifs) {
      std::stringstream ss;
      ss << ifs.rdbuf();
      const auto j = nlohmann::json::parse(ss.str(), nullptr, false);
      if (j.is_object() && j.contains("config_token") &&
          j["config_token"].is_string()) {
        const std::string expected_pub =
            j.value("trusted_pubkey", std::string());
        if (!IsLowerOrUpperHex(expected_pub, 64)) {
          LOG_WARN("Ignored hagedesk.server.json without valid trusted_pubkey anchor");
          return std::nullopt;
        }
        std::string err;
        if (auto prof = ParseAndVerifyServerToken(
                j["config_token"].get<std::string>(), &err, expected_pub)) {
          LOG_INFO("Loaded verified server profile '{}' from hagedesk.server.json",
                   prof->name);
          return prof;
        }
        LOG_WARN("Ignored invalid hagedesk.server.json: {}", err);
      }
    }
  }
  return std::nullopt;
}

std::string ComputeServerProfileId(const ServerProfile& profile) {
  const std::string basis =
      profile.signal_host + ":" + std::to_string(profile.signal_port) + "|" +
      profile.server_pubkey.substr(0, std::min<size_t>(16, profile.server_pubkey.size()));
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int len = 0;
  if (EVP_Digest(basis.data(), basis.size(), digest, &len, EVP_sha256(),
                 nullptr) != 1) {
    return "custom";
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(16);
  for (size_t i = 0; i < 8 && i < len; ++i) {
    out.push_back(kHex[digest[i] >> 4]);
    out.push_back(kHex[digest[i] & 0x0F]);
  }
  return out;
}

bool ApplyServerProfile(crossdesk::ConfigCenter& config,
                        const ServerProfile& profile) {
  if (profile.signal_host.empty() || profile.signal_port <= 0) return false;
  // SetServerEndpoint MUST precede SetSelfHosted(true): ConfigCenter rejects
  // enabling self-hosted mode when signal_server_host_/port_ are still empty
  // on a fresh portable installation.
  config.SetServerEndpoint(profile.signal_host, profile.signal_port);
  config.SetSelfHosted(true);
  config.SetHubServerUrl(profile.hub_url);
  config.SetTlsCustomCaPem(profile.ca_pem);
  config.SetTlsSpkiPinSha256(profile.leaf_spki_pin_hex);
  config.SetServerProfileId(ComputeServerProfileId(profile));
  // The advertised relay cap bounds the sender on relayed paths. The relay
  // start estimate alone keeps probing past a bandwidth-limited relay.
  const int relay_max_bps = static_cast<int>(std::clamp<int64_t>(
      profile.relay_max_bitrate_bps, int64_t{0}, int64_t{100'000'000}));
  config.SetRelayMaxBitrateBps(relay_max_bps);
  MiniRtcSetCustomTlsTrust(profile.ca_pem.c_str(),
                           profile.leaf_spki_pin_hex.c_str());
  LOG_INFO("Applied HageDesk server profile '{}' (signal={}:{}, hub={}, "
           "relay_max_bitrate_bps={})",
           profile.name, profile.signal_host, profile.signal_port,
           profile.hub_url, relay_max_bps);
  return true;
}

}  // namespace hagedesk
