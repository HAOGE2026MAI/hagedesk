#include "machine_identity.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

#include "private_file.h"
#include "rd_log.h"

#ifdef _WIN32
#include <shlobj.h>
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#endif

namespace hagedesk {
using crossdesk::get_logger;

namespace {

std::string HexLower(const unsigned char* data, size_t len) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out.push_back(kHex[data[i] >> 4]);
    out.push_back(kHex[data[i] & 0x0F]);
  }
  return out;
}

std::string TrimAscii(std::string s) {
  auto is_ws = [](unsigned char c) { return std::isspace(c) != 0; };
  while (!s.empty() && is_ws(static_cast<unsigned char>(s.front()))) {
    s.erase(s.begin());
  }
  while (!s.empty() && is_ws(static_cast<unsigned char>(s.back()))) {
    s.pop_back();
  }
  return s;
}

std::string ToLowerAscii(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

bool IsDummyUuidString(const std::string& raw) {
  std::string hex;
  hex.reserve(raw.size());
  for (unsigned char c : raw) {
    if (std::isxdigit(c)) hex.push_back(static_cast<char>(std::tolower(c)));
  }
  if (hex.size() < 16) return true;
  const bool all_same = std::all_of(
      hex.begin(), hex.end(), [&](char c) { return c == hex.front(); });
  if (all_same) return true;
  // Common unprogrammed motherboard / BIOS dummy UUIDs (AMI, ASUS, Gigabyte, OEM)
  static const char* kDummyList[] = {
      "03000200040005000006000700080009",
      "00020003000400050006000700080009",
      "00000000000000000000000000000001",
      "12345678123412341234123456789abc",
      "11111111222233334444555555555555",
      "0102030405060708090a0b0c0d0e0f10",
  };
  for (const char* dummy : kDummyList) {
    if (hex == dummy) return true;
  }
  return false;
}

std::filesystem::path GetPersistentBaseDir() {
#ifdef _WIN32
  PWSTR path_buf = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path_buf)) &&
      path_buf && *path_buf) {
    std::filesystem::path base(path_buf);
    CoTaskMemFree(path_buf);
    return base / L"HageDesk";
  }
  if (path_buf) CoTaskMemFree(path_buf);
  if (const wchar_t* env = _wgetenv(L"LOCALAPPDATA"); env && *env) {
    return std::filesystem::path(env) / L"HageDesk";
  }
  return {};
#elif defined(__APPLE__)
  if (const char* home = std::getenv("HOME"); home && *home) {
    return std::filesystem::path(home) / "Library" / "Application Support" / "HageDesk";
  }
  return {};
#else
  if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) {
    return std::filesystem::path(xdg) / "HageDesk";
  }
  if (const char* home = std::getenv("HOME"); home && *home) {
    return std::filesystem::path(home) / ".local" / "share" / "HageDesk";
  }
  return {};
#endif
}

std::string ReadSmallTextFile(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs) return {};
  std::string line;
  std::getline(ifs, line);
  return TrimAscii(line);
}

bool WriteBytesAtomically(const std::filesystem::path& target,
                          const std::string& content) {
  std::error_code ec;
  if (!target.parent_path().empty()) {
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) return false;
  }
  auto tmp = target;
  tmp += ".tmp-" + std::to_string(
      std::chrono::steady_clock::now().time_since_epoch().count());
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
    if (!ofs.good()) {
      ofs.close();
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }
#ifdef _WIN32
  if (!MoveFileExW(tmp.c_str(), target.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  return true;
#else
  std::filesystem::rename(tmp, target, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  return true;
#endif
}

std::string ReadBinaryFile(const std::filesystem::path& path, size_t max_bytes) {
  std::error_code ec;
  const auto sz = std::filesystem::file_size(path, ec);
  if (ec || sz == 0 || sz > max_bytes) return {};
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs) return {};
  std::string data(static_cast<size_t>(sz), '\0');
  ifs.read(data.data(), static_cast<std::streamsize>(sz));
  if (static_cast<size_t>(ifs.gcount()) != static_cast<size_t>(sz)) return {};
  return data;
}

#ifdef _WIN32
struct RawSmbiosHeader {
  BYTE used_20_calling_method;
  BYTE smbios_major_version;
  BYTE smbios_minor_version;
  BYTE dmi_revision;
  DWORD length;
};

std::string ReadWindowsSmbiosUuid() {
  constexpr DWORD kRsmb = 0x52534D42;  // 'RSMB'
  const UINT required = GetSystemFirmwareTable(kRsmb, 0, nullptr, 0);
  if (required <= sizeof(RawSmbiosHeader) || required > 4 * 1024 * 1024) {
    return {};
  }
  std::vector<unsigned char> buf(required);
  if (GetSystemFirmwareTable(kRsmb, 0, buf.data(), required) != required) {
    return {};
  }
  RawSmbiosHeader hdr{};
  std::memcpy(&hdr, buf.data(), sizeof(hdr));
  const size_t table_offset = sizeof(RawSmbiosHeader);
  const size_t table_end =
      std::min<size_t>(buf.size(), table_offset + static_cast<size_t>(hdr.length));
  size_t pos = table_offset;
  while (pos + 4 <= table_end) {
    const unsigned char type = buf[pos];
    const unsigned char len = buf[pos + 1];
    if (len < 4 || pos + len > table_end) break;
    // Type 1 = System Information; SMBIOS 2.1+ puts the 16-byte UUID at offset 8.
    if (type == 1 && len >= 24) {
      const unsigned char* uuid_ptr = buf.data() + pos + 8;
      if (IsValidHardwareUuidBytes(uuid_ptr)) {
        return FormatSmbiosUuid(uuid_ptr);
      }
      break;
    }
    // Type 127 = End-of-Table
    if (type == 127) break;
    // Skip unformatted string-set terminated by two consecutive NUL bytes.
    size_t next = pos + len;
    while (next + 1 < table_end && !(buf[next] == 0 && buf[next + 1] == 0)) {
      ++next;
    }
    if (next + 1 >= table_end) break;
    pos = next + 2;
  }
  return {};
}

std::string ReadWindowsMachineGuid() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", 0,
                    KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
    return {};
  }
  wchar_t wbuf[128] = {};
  DWORD type = 0;
  DWORD bytes = sizeof(wbuf) - sizeof(wchar_t);
  const LONG rc = RegQueryValueExW(key, L"MachineGuid", nullptr, &type,
                                   reinterpret_cast<LPBYTE>(wbuf), &bytes);
  RegCloseKey(key);
  if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) ||
      bytes == 0) {
    return {};
  }
  const int utf8_len = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, nullptr, 0,
                                           nullptr, nullptr);
  if (utf8_len <= 1) return {};
  std::string out(static_cast<size_t>(utf8_len - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, out.data(), utf8_len, nullptr,
                      nullptr);
  out = ToLowerAscii(TrimAscii(out));
  return IsDummyUuidString(out) ? std::string{} : out;
}
#elif defined(__APPLE__)
std::string ReadMacPlatformUuid() {
  io_registry_entry_t root = IOServiceGetMatchingService(
      0, IOServiceMatching("IOPlatformExpertDevice"));
  if (!root) return {};
  CFTypeRef ref = IORegistryEntryCreateCFProperty(
      root, CFSTR(kIOPlatformUUIDKey), kCFAllocatorDefault, 0);
  IOObjectRelease(root);
  if (!ref) return {};
  std::string out;
  if (CFGetTypeID(ref) == CFStringGetTypeID()) {
    char buf[128] = {};
    if (CFStringGetCString(static_cast<CFStringRef>(ref), buf, sizeof(buf),
                           kCFStringEncodingUTF8)) {
      out = ToLowerAscii(TrimAscii(buf));
    }
  }
  CFRelease(ref);
  return IsDummyUuidString(out) ? std::string{} : out;
}
#else
std::string ReadLinuxHardwareId(std::string* source_tag) {
  const std::string dmi = ToLowerAscii(
      ReadSmallTextFile("/sys/class/dmi/id/product_uuid"));
  if (!dmi.empty() && !IsDummyUuidString(dmi)) {
    if (source_tag) *source_tag = "dmi";
    return dmi;
  }
  for (const char* path : {"/etc/machine-id", "/var/lib/dbus/machine-id"}) {
    const std::string mid = ToLowerAscii(ReadSmallTextFile(path));
    if (!mid.empty() && !IsDummyUuidString(mid)) {
      if (source_tag) *source_tag = "linux-machine-id";
      return mid;
    }
  }
  return {};
}
#endif

std::string LoadOrCreateFallbackAnchorId() {
  const auto base = GetPersistentBaseDir();
  if (!base.empty()) {
    const auto anchor_path = base / "machine_anchor.id";
    const std::string existing = ToLowerAscii(ReadSmallTextFile(anchor_path));
    if (existing.size() >= 32 && !IsDummyUuidString(existing)) {
      return existing;
    }
    unsigned char rnd[16] = {};
    if (RAND_bytes(rnd, sizeof(rnd)) == 1) {
      const std::string created = HexLower(rnd, sizeof(rnd));
      WriteBytesAtomically(anchor_path, created + "\n");
      return created;
    }
  }
  unsigned char rnd[16] = {};
  RAND_bytes(rnd, sizeof(rnd));
  return HexLower(rnd, sizeof(rnd));
}

std::string ComputeMachineId() {
#ifdef _WIN32
  // Prefer SMBIOS System UUID (motherboard firmware), which survives both
  // HageDesk reinstalls/portable moves AND full Windows reinstalls.
  if (const std::string smbios = ReadWindowsSmbiosUuid(); !smbios.empty()) {
    return DeriveMachineId("smbios", smbios);
  }
  if (const std::string guid = ReadWindowsMachineGuid(); !guid.empty()) {
    return DeriveMachineId("win-guid", guid);
  }
#elif defined(__APPLE__)
  if (const std::string uuid = ReadMacPlatformUuid(); !uuid.empty()) {
    return DeriveMachineId("macos-uuid", uuid);
  }
#else
  std::string src;
  if (const std::string lid = ReadLinuxHardwareId(&src); !lid.empty()) {
    return DeriveMachineId(src, lid);
  }
#endif
  return DeriveMachineId("anchor", LoadOrCreateFallbackAnchorId());
}

void QuarantineForeignFile(const std::filesystem::path& path,
                           const std::string& stamp) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return;
  auto backup = path;
  backup += ".foreign-" + stamp;
  std::filesystem::rename(path, backup, ec);
  if (ec) {
    std::filesystem::remove(path, ec);
  }
}

}  // namespace

bool IsValidHardwareUuidBytes(const unsigned char uuid[16]) {
  if (!uuid) return false;
  const std::string formatted = FormatSmbiosUuid(uuid);
  return !IsDummyUuidString(formatted);
}

std::string FormatSmbiosUuid(const unsigned char uuid[16]) {
  if (!uuid) return {};
  // Per SMBIOS 2.6+ specification, the first three fields (4, 2, 2 bytes) are
  // encoded little-endian and the last 8 bytes are big-endian.
  char buf[40] = {};
  std::snprintf(
      buf, sizeof(buf),
      "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      uuid[3], uuid[2], uuid[1], uuid[0], uuid[5], uuid[4], uuid[7], uuid[6],
      uuid[8], uuid[9], uuid[10], uuid[11], uuid[12], uuid[13], uuid[14],
      uuid[15]);
  return std::string(buf);
}

std::string DeriveMachineId(const std::string& source_tag,
                            const std::string& canonical_raw_id) {
  const std::string input =
      "hagedesk-machine-v1:" + source_tag + ":" + ToLowerAscii(TrimAscii(canonical_raw_id));
  unsigned char digest[EVP_MAX_MD_SIZE] = {};
  unsigned int digest_len = 0;
  if (EVP_Digest(input.data(), input.size(), digest, &digest_len, EVP_sha256(),
                 nullptr) == 1 &&
      digest_len >= 16) {
    return "m1-" + HexLower(digest, 16);
  }
  return {};
}

const std::string& GetMachineId() {
  static std::once_flag once;
  static std::string cached;
  std::call_once(once, []() {
    cached = ComputeMachineId();
    LOG_INFO("Resolved permanent machine_id={}", FormatShortMachineId(cached));
  });
  return cached;
}

std::string FormatShortMachineId(const std::string& machine_id) {
  std::string hex = machine_id;
  if (hex.rfind("m1-", 0) == 0 || hex.rfind("M1-", 0) == 0) {
    hex = hex.substr(3);
  }
  std::string upper;
  upper.reserve(12);
  for (unsigned char c : hex) {
    if (std::isalnum(c)) {
      upper.push_back(static_cast<char>(std::toupper(c)));
      if (upper.size() == 12) break;
    }
  }
  if (upper.size() < 12) return machine_id;
  return "M1-" + upper.substr(0, 4) + "-" + upper.substr(4, 4) + "-" +
         upper.substr(8, 4);
}

std::filesystem::path GetMachineIdentityBackupDir(const std::string& machine_id) {
  if (machine_id.empty()) return {};
  const auto base = GetPersistentBaseDir();
  if (base.empty()) return {};
  return base / "machine_identity" / machine_id;
}

void PrepareMachineIdentityStorage(const std::filesystem::path& config_dir,
                                   const std::filesystem::path& cache_dir,
                                   const std::string& machine_id) {
  if (machine_id.empty() || config_dir.empty() || cache_dir.empty()) return;
  try {
    std::error_code ec;
    std::filesystem::create_directories(config_dir, ec);
    std::filesystem::create_directories(cache_dir, ec);

    const auto stamp_path = cache_dir / "machine_id.txt";
    const std::string stamped = ReadSmallTextFile(stamp_path);

    // If this portable folder was copied from another computer, do NOT reuse
    // the foreign PC's device ID or signing key.
    if (!stamped.empty() && stamped != machine_id) {
      const std::string ts = std::to_string(
          std::chrono::duration_cast<std::chrono::seconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count());
      LOG_WARN("Portable data directory belonged to another machine; rotating local identity files");
      QuarantineForeignFile(config_dir / "trusted-devices" / "identity.json", ts);
      QuarantineForeignFile(config_dir / "trusted-devices" / "devices.json", ts);
      for (const char* name : {"secure_cache_v3.enc", "secure_cache_v2.enc", "secure_cache.enc"}) {
        QuarantineForeignFile(cache_dir / name, ts);
      }
    }

    const auto backup_dir = GetMachineIdentityBackupDir(machine_id);
    if (!backup_dir.empty() && backup_dir != config_dir && backup_dir != cache_dir) {
      // 1. Restore Ed25519 device signing identity AND trusted-devices list if
      // absent in this install dir. TrustedDevices requires devices.json
      // alongside an initialized identity.json, otherwise it moves the restored
      // identity to .bak-* and mints a mismatched keypair (causing signal 1008).
      const auto local_trust_dir = config_dir / "trusted-devices";
      const auto local_id_file = local_trust_dir / "identity.json";
      const auto local_devices_file = local_trust_dir / "devices.json";
      const auto backup_id_file = backup_dir / "identity.json";
      const auto backup_devices_file = backup_dir / "devices.json";
      if (!std::filesystem::exists(local_id_file, ec) &&
          std::filesystem::exists(backup_id_file, ec)) {
        try {
          std::string text = crossdesk::private_file::Read(backup_id_file);
          if (!text.empty()) {
            crossdesk::private_file::EnsureDirectory(local_trust_dir, true);
            crossdesk::private_file::Write(local_id_file, text);
            OPENSSL_cleanse(text.data(), text.size());
            if (!std::filesystem::exists(local_devices_file, ec)) {
              std::string devices_text;
              if (std::filesystem::exists(backup_devices_file, ec)) {
                devices_text = crossdesk::private_file::Read(backup_devices_file);
              }
              if (devices_text.empty()) {
                // Upgrade from v1.1.3-v1.1.6 backups that only mirrored identity.json.
                devices_text = R"({"devices":[],"version":2})";
              }
              crossdesk::private_file::Write(local_devices_file, devices_text);
            }
            LOG_INFO("Restored machine-persistent Ed25519 identity into current installation");
          }
        } catch (const std::exception& e) {
          LOG_WARN("Skipped restoring identity.json backup: {}", e.what());
        }
      }

      // 2. Restore 9-digit credential cache if absent in this install dir.
      const auto local_cache = cache_dir / "secure_cache_v3.enc";
      const auto backup_cache = backup_dir / "secure_cache_v3.enc";
      if (!std::filesystem::exists(local_cache, ec) &&
          std::filesystem::exists(backup_cache, ec)) {
        const std::string bytes = ReadBinaryFile(backup_cache, 64 * 1024);
        if (!bytes.empty() && WriteBytesAtomically(local_cache, bytes)) {
          LOG_INFO("Restored machine-persistent 9-digit device cache into current installation");
        }
      }
    }

    if (stamped != machine_id) {
      WriteBytesAtomically(stamp_path, machine_id + "\n");
    }
  } catch (const std::exception& e) {
    LOG_WARN("PrepareMachineIdentityStorage warning: {}", e.what());
  }
}

void BackupMachineIdentityFiles(const std::filesystem::path& config_dir,
                                const std::filesystem::path& cache_dir,
                                const std::string& machine_id) {
  if (machine_id.empty() || config_dir.empty() || cache_dir.empty()) return;
  try {
    const auto backup_dir = GetMachineIdentityBackupDir(machine_id);
    if (backup_dir.empty() || backup_dir == config_dir || backup_dir == cache_dir) {
      return;
    }
    std::error_code ec;
    crossdesk::private_file::EnsureDirectory(backup_dir, true);

    const auto local_id_file = config_dir / "trusted-devices" / "identity.json";
    if (std::filesystem::exists(local_id_file, ec)) {
      try {
        std::string text = crossdesk::private_file::Read(local_id_file);
        if (!text.empty()) {
          const auto dst = backup_dir / "identity.json";
          bool same = false;
          if (std::filesystem::exists(dst, ec)) {
            try {
              std::string existing = crossdesk::private_file::Read(dst);
              same = (existing == text);
              OPENSSL_cleanse(existing.data(), existing.size());
            } catch (...) {
            }
          }
          if (!same) {
            crossdesk::private_file::Write(dst, text);
          }
          OPENSSL_cleanse(text.data(), text.size());
        }
      } catch (const std::exception& e) {
        LOG_WARN("Could not mirror identity.json backup: {}", e.what());
      }
    }

    const auto local_devices_file = config_dir / "trusted-devices" / "devices.json";
    if (std::filesystem::exists(local_devices_file, ec)) {
      try {
        std::string text = crossdesk::private_file::Read(local_devices_file);
        if (!text.empty()) {
          const auto dst = backup_dir / "devices.json";
          bool same = false;
          if (std::filesystem::exists(dst, ec)) {
            try {
              same = (crossdesk::private_file::Read(dst) == text);
            } catch (...) {
            }
          }
          if (!same) {
            crossdesk::private_file::Write(dst, text);
          }
        }
      } catch (const std::exception& e) {
        LOG_WARN("Could not mirror devices.json backup: {}", e.what());
      }
    }

    const auto local_cache = cache_dir / "secure_cache_v3.enc";
    if (std::filesystem::exists(local_cache, ec)) {
      const std::string bytes = ReadBinaryFile(local_cache, 64 * 1024);
      if (!bytes.empty()) {
        const auto dst = backup_dir / "secure_cache_v3.enc";
        const std::string prev = ReadBinaryFile(dst, 64 * 1024);
        if (prev != bytes) {
          WriteBytesAtomically(dst, bytes);
        }
      }
    }

    const auto stamp_path = cache_dir / "machine_id.txt";
    if (ReadSmallTextFile(stamp_path) != machine_id) {
      WriteBytesAtomically(stamp_path, machine_id + "\n");
    }
  } catch (const std::exception& e) {
    LOG_WARN("BackupMachineIdentityFiles warning: {}", e.what());
  }
}

bool LoadRememberLoginPreference(const std::string& machine_id) {
  if (machine_id.empty()) return true;
  try {
    const auto backup_dir = GetMachineIdentityBackupDir(machine_id);
    if (backup_dir.empty()) return true;
    const auto prefs_path = backup_dir / "hub_prefs.json";
    std::error_code ec;
    if (!std::filesystem::exists(prefs_path, ec)) return true;
    const std::string text = ReadSmallTextFile(prefs_path);
    if (text.empty()) return true;
    const auto pos = text.find("\"remember_login\"");
    if (pos == std::string::npos) return true;
    const auto colon = text.find(':', pos + 16);
    if (colon == std::string::npos) return true;
    size_t val_pos = colon + 1;
    while (val_pos < text.size() &&
           (text[val_pos] == ' ' || text[val_pos] == '\t' ||
            text[val_pos] == '\r' || text[val_pos] == '\n')) {
      ++val_pos;
    }
    if (text.compare(val_pos, 5, "false") == 0) return false;
    return true;
  } catch (...) {
    return true;
  }
}

bool SaveRememberLoginPreference(const std::string& machine_id,
                                 bool remember_login) {
  if (machine_id.empty()) return false;
  try {
    const auto backup_dir = GetMachineIdentityBackupDir(machine_id);
    if (backup_dir.empty()) return false;
    crossdesk::private_file::EnsureDirectory(backup_dir, true);
    const std::string payload =
        std::string("{\"remember_login\":") +
        (remember_login ? "true" : "false") + "}\n";
    return WriteBytesAtomically(backup_dir / "hub_prefs.json", payload);
  } catch (const std::exception& e) {
    LOG_WARN("SaveRememberLoginPreference warning: {}", e.what());
    return false;
  }
}

bool LoadDarkThemePreference(const std::string& machine_id) {
  if (machine_id.empty()) return false;
  try {
    const auto backup_dir = GetMachineIdentityBackupDir(machine_id);
    if (backup_dir.empty()) return false;
    const auto prefs_path = backup_dir / "ui_prefs.json";
    std::error_code ec;
    if (!std::filesystem::exists(prefs_path, ec)) return false;
    const std::string text = ReadSmallTextFile(prefs_path);
    if (text.empty()) return false;
    const auto pos = text.find("\"dark_theme\"");
    if (pos == std::string::npos) return false;
    const auto colon = text.find(':', pos + 12);
    if (colon == std::string::npos) return false;
    size_t val_pos = colon + 1;
    while (val_pos < text.size() &&
           (text[val_pos] == ' ' || text[val_pos] == '\t' ||
            text[val_pos] == '\r' || text[val_pos] == '\n')) {
      ++val_pos;
    }
    return text.compare(val_pos, 4, "true") == 0;
  } catch (...) {
    return false;
  }
}

bool SaveDarkThemePreference(const std::string& machine_id, bool dark_theme) {
  if (machine_id.empty()) return false;
  try {
    const auto backup_dir = GetMachineIdentityBackupDir(machine_id);
    if (backup_dir.empty()) return false;
    crossdesk::private_file::EnsureDirectory(backup_dir, true);
    const std::string payload =
        std::string("{\"dark_theme\":") + (dark_theme ? "true" : "false") +
        "}\n";
    return WriteBytesAtomically(backup_dir / "ui_prefs.json", payload);
  } catch (const std::exception& e) {
    LOG_WARN("SaveDarkThemePreference warning: {}", e.what());
    return false;
  }
}

}  // namespace hagedesk
