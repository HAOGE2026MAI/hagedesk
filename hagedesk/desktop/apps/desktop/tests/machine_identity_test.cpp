#include "hagedesk/machine_identity.h"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "private_file.h"

int main() {
  using namespace hagedesk;

  // 1. Dummy UUID rejection (all-0, all-FF, identical bytes, AMI dummy)
  const unsigned char all_zero[16] = {};
  assert(!IsValidHardwareUuidBytes(all_zero));

  unsigned char all_ff[16];
  for (auto& b : all_ff) b = 0xFF;
  assert(!IsValidHardwareUuidBytes(all_ff));

  // SMBIOS bytes for 03000200-0400-0500-0006-000700080009 (little-endian first 3 fields)
  const unsigned char ami_dummy[16] = {
      0x00, 0x02, 0x00, 0x03, 0x00, 0x04, 0x00, 0x05,
      0x00, 0x06, 0x00, 0x07, 0x00, 0x08, 0x00, 0x09};
  assert(FormatSmbiosUuid(ami_dummy) == "03000200-0400-0500-0006-000700080009");
  assert(!IsValidHardwareUuidBytes(ami_dummy));

  // 2. Valid SMBIOS UUID formatting & deterministic derivation
  const unsigned char valid_uuid[16] = {
      0xDA, 0x8E, 0x6D, 0xD1, 0x15, 0x48, 0x59, 0x9E,
      0x4A, 0xB1, 0x03, 0xB3, 0x7B, 0x7A, 0xA5, 0xB9};
  assert(FormatSmbiosUuid(valid_uuid) == "d16d8eda-4815-9e59-4ab1-03b37b7aa5b9");
  assert(IsValidHardwareUuidBytes(valid_uuid));

  const std::string id1 = DeriveMachineId("smbios", "D16D8EDA-4815-9E59-4AB1-03B37B7AA5B9");
  const std::string id2 = DeriveMachineId("smbios", "d16d8eda-4815-9e59-4ab1-03b37b7aa5b9");
  const std::string id3 = DeriveMachineId("smbios", "11111111-4815-9e59-4ab1-03b37b7aa5b9");
  assert(id1.size() == 35 && id1.rfind("m1-", 0) == 0);
  assert(id1 == id2);
  assert(id1 != id3);

  const std::string short_id = FormatShortMachineId(id1);
  assert(short_id.size() == 17 && short_id.rfind("M1-", 0) == 0);
  assert(short_id[7] == '-' && short_id[12] == '-');

  // 3. Live host GetMachineId() stability
  const std::string host_a = GetMachineId();
  const std::string host_b = GetMachineId();
  assert(!host_a.empty() && host_a == host_b);
  assert(host_a.rfind("m1-", 0) == 0);

  // 4. Backup & reinstall restore + foreign-PC quarantine using isolated temp dirs
  const std::string suffix = std::to_string(
      std::chrono::steady_clock::now().time_since_epoch().count());
  const std::string fake_machine_a = DeriveMachineId("test", "pc-a-" + suffix);
  const std::string fake_machine_b = DeriveMachineId("test", "pc-b-" + suffix);
  const auto tmp_root = std::filesystem::temp_directory_path() / ("hagedesk_mid_test_" + suffix);
  const auto install1 = tmp_root / "install1";
  const auto install2 = tmp_root / "install2";
  const auto copied_to_b = tmp_root / "copied_to_b";

  // Simulate first install on PC-A writing identity.json + secure_cache_v3.enc
  crossdesk::private_file::EnsureDirectory(install1 / "trusted-devices", true);
  crossdesk::private_file::Write(install1 / "trusted-devices" / "identity.json",
                                 R"({"version":1,"key":"pc-a-secret"})");
  {
    std::ofstream ofs(install1 / "secure_cache_v3.enc", std::ios::binary);
    ofs << "FAKE_CACHE_PC_A";
  }
  BackupMachineIdentityFiles(install1, install1, fake_machine_a);

  // Simulate fresh reinstall on PC-A into install2 (legacy backup without devices.json)
  // -> must restore identity.json, synthesize valid v2 devices.json, and restore cache!
  PrepareMachineIdentityStorage(install2, install2, fake_machine_a);
  assert(crossdesk::private_file::Read(install2 / "trusted-devices" / "identity.json") ==
         R"({"version":1,"key":"pc-a-secret"})");
  assert(crossdesk::private_file::Read(install2 / "trusted-devices" / "devices.json") ==
         R"({"devices":[],"version":2})");
  {
    std::ifstream ifs(install2 / "secure_cache_v3.enc", std::ios::binary);
    std::string content;
    ifs >> content;
    assert(content == "FAKE_CACHE_PC_A");
  }

  // Simulate backing up explicit devices.json and restoring into install3
  const auto install3 = tmp_root / "install3";
  crossdesk::private_file::Write(install1 / "trusted-devices" / "devices.json",
                                 R"({"devices":[{"device_id":"123456789"}],"version":2})");
  BackupMachineIdentityFiles(install1, install1, fake_machine_a);
  PrepareMachineIdentityStorage(install3, install3, fake_machine_a);
  assert(crossdesk::private_file::Read(install3 / "trusted-devices" / "devices.json") ==
         R"({"devices":[{"device_id":"123456789"}],"version":2})");

  // Simulate copying install2 portable directory onto a DIFFERENT PC (PC-B):
  // foreign files must be quarantined so PC-B never reuses PC-A's identity!
  std::filesystem::create_directories(copied_to_b / "trusted-devices");
  crossdesk::private_file::EnsureDirectory(copied_to_b / "trusted-devices", true);
  crossdesk::private_file::Write(copied_to_b / "trusted-devices" / "identity.json",
                                 R"({"version":1,"key":"pc-a-secret"})");
  {
    std::ofstream ofs(copied_to_b / "secure_cache_v3.enc", std::ios::binary);
    ofs << "FAKE_CACHE_PC_A";
  }
  {
    std::ofstream ofs(copied_to_b / "machine_id.txt", std::ios::binary);
    ofs << fake_machine_a << "\n";
  }
  PrepareMachineIdentityStorage(copied_to_b, copied_to_b, fake_machine_b);
  assert(!std::filesystem::exists(copied_to_b / "trusted-devices" / "identity.json"));
  assert(!std::filesystem::exists(copied_to_b / "secure_cache_v3.enc"));

  // 5. Machine-persistent remember-login & UI theme preferences survive upgrades
  assert(LoadRememberLoginPreference(fake_machine_a) == true);
  assert(SaveRememberLoginPreference(fake_machine_a, false));
  assert(LoadRememberLoginPreference(fake_machine_a) == false);
  assert(SaveRememberLoginPreference(fake_machine_a, true));
  assert(LoadRememberLoginPreference(fake_machine_a) == true);

  assert(LoadDarkThemePreference(fake_machine_a) == false);
  assert(SaveDarkThemePreference(fake_machine_a, true));
  assert(LoadDarkThemePreference(fake_machine_a) == true);
  assert(SaveDarkThemePreference(fake_machine_a, false));
  assert(LoadDarkThemePreference(fake_machine_a) == false);

  // Cleanup temp & backup test dirs
  std::error_code ec;
  std::filesystem::remove_all(tmp_root, ec);
  if (const auto bdir = GetMachineIdentityBackupDir(fake_machine_a); !bdir.empty()) {
    std::filesystem::remove_all(bdir, ec);
  }
  if (const auto bdir = GetMachineIdentityBackupDir(fake_machine_b); !bdir.empty()) {
    std::filesystem::remove_all(bdir, ec);
  }

  std::cout << "machine_identity_test PASS (host=" << FormatShortMachineId(host_a)
            << ")\n";
  return 0;
}
