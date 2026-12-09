#ifndef _HAGEDESK_MACHINE_IDENTITY_H_
#define _HAGEDESK_MACHINE_IDENTITY_H_

#include <filesystem>
#include <string>

namespace hagedesk {

// Returns a stable, hardware-anchored unique machine identifier ("m1-<32 hex>")
// derived via SHA-256 from SMBIOS System UUID (preferred, survives OS reinstall)
// with fallback to OS machine GUID (HKLM MachineGuid / /etc/machine-id /
// IOPlatformUUID) and finally a persistent out-of-app-dir anchor file.
// Never changes across HageDesk reinstalls, upgrades, or portable folder moves.
const std::string& GetMachineId();

// Pure helpers exposed for deterministic unit testing.
bool IsValidHardwareUuidBytes(const unsigned char uuid[16]);
std::string FormatSmbiosUuid(const unsigned char uuid[16]);
std::string DeriveMachineId(const std::string& source_tag,
                            const std::string& canonical_raw_id);

// Formats "m1-<32 hex>" into a compact readable badge, e.g. "M1-A3F8-91C2-4B7E".
std::string FormatShortMachineId(const std::string& machine_id);

// Returns the per-machine persistent backup directory located outside the
// portable installation directory (e.g. %LOCALAPPDATA%\HageDesk\machine_identity\<id>).
std::filesystem::path GetMachineIdentityBackupDir(const std::string& machine_id);

// Ensures portable/reinstalled directories on the same computer inherit the
// machine's existing signaling identity (trusted-devices/identity.json and
// secure_cache_v3.enc), while isolating a portable folder copied from a
// different PC so two machines never collide on the same 9-digit device ID.
void PrepareMachineIdentityStorage(const std::filesystem::path& config_dir,
                                   const std::filesystem::path& cache_dir,
                                   const std::string& machine_id);

// Mirrors the active trusted-devices/identity.json and/or secure_cache_v3.enc
// to the out-of-install persistent backup directory for this machine_id.
void BackupMachineIdentityFiles(const std::filesystem::path& config_dir,
                                const std::filesystem::path& cache_dir,
                                const std::string& machine_id);

// Loads/saves the machine-persistent "save login & auto-login" preference
// outside the portable app directory so it survives version upgrades.
// Defaults to true when not yet configured.
bool LoadRememberLoginPreference(const std::string& machine_id);
bool SaveRememberLoginPreference(const std::string& machine_id,
                                 bool remember_login);

// Loads/saves the machine-persistent UI theme preference (Mist Light vs
// Obsidian Dark) outside the portable app directory so it survives upgrades.
bool LoadDarkThemePreference(const std::string& machine_id);
bool SaveDarkThemePreference(const std::string& machine_id, bool dark_theme);

}  // namespace hagedesk

#endif
