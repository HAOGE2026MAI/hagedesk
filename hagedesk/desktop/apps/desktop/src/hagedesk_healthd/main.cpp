// HageDeskHealthd - Watchdog & Windows Display CCD Topology Restore Daemon
// Snapshots physical monitor topology via QueryDisplayConfig before virtual
// display or resolution overrides, watches main HageDesk PID, and automatically
// restores physical displays via SetDisplayConfig + restarts host on crash.

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

using json = nlohmann::json;

#ifdef _WIN32
bool SnapshotDisplayConfig(const std::string& snapshot_path) {
  UINT32 path_count = 0;
  UINT32 mode_count = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count,
                                  &mode_count) != ERROR_SUCCESS) {
    return false;
  }
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(),
                         &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
    return false;
  }
  paths.resize(path_count);
  modes.resize(mode_count);

  json j_paths = json::array();
  for (const auto& p : paths) {
    j_paths.push_back({
        {"src_adapter_low", p.sourceInfo.adapterId.LowPart},
        {"src_adapter_high", p.sourceInfo.adapterId.HighPart},
        {"src_id", p.sourceInfo.id},
        {"src_mode_idx", p.sourceInfo.modeInfoIdx},
        {"tgt_adapter_low", p.targetInfo.adapterId.LowPart},
        {"tgt_adapter_high", p.targetInfo.adapterId.HighPart},
        {"tgt_id", p.targetInfo.id},
        {"tgt_mode_idx", p.targetInfo.modeInfoIdx},
        {"flags", p.flags},
    });
  }
  const json out = {
      {"schema", 1},
      {"active_paths", path_count},
      {"active_modes", mode_count},
      {"paths", j_paths},
  };
  std::ofstream ofs(snapshot_path, std::ios::binary | std::ios::trunc);
  if (!ofs) return false;
  ofs << out.dump(2);
  return true;
}

bool RestorePhysicalDisplayTopology() {
  // Restore persisted OS display topology (re-enabling physical monitors if
  // privacy screen / virtual display exited abnormally).
  const LONG status = SetDisplayConfig(
      0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT);
  return status == ERROR_SUCCESS;
}

bool LaunchProcess(const std::string& exe_path) {
  if (exe_path.empty()) return false;
  const int wlen = MultiByteToWideChar(CP_UTF8, 0, exe_path.c_str(), -1, nullptr, 0);
  if (wlen <= 1) return false;
  std::wstring wexe(static_cast<size_t>(wlen), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, exe_path.c_str(), -1, wexe.data(), wlen);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(wexe.c_str(), nullptr, nullptr, nullptr, FALSE,
                                 0, nullptr, nullptr, &si, &pi);
  if (ok) {
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
  }
  return false;
}
#endif

}  // namespace

int main(int argc, char** argv) {
  std::string snapshot_path = "display_ccd_snapshot.json";
  std::string restart_exe;
  unsigned long watch_pid = 0;
  bool snapshot_only = false;
  bool restore_only = false;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--snapshot" && i + 1 < argc) {
      snapshot_path = argv[++i];
      snapshot_only = true;
    } else if (arg == "--restore") {
      restore_only = true;
    } else if (arg == "--watch-pid" && i + 1 < argc) {
      watch_pid = std::strtoul(argv[++i], nullptr, 10);
    } else if (arg == "--exe" && i + 1 < argc) {
      restart_exe = argv[++i];
    }
  }

#ifdef _WIN32
  if (snapshot_only) {
    return SnapshotDisplayConfig(snapshot_path) ? 0 : 1;
  }
  if (restore_only) {
    return RestorePhysicalDisplayTopology() ? 0 : 1;
  }
  if (watch_pid == 0) {
    std::cout << "HageDeskHealthd ready (--snapshot <file> | --restore | --watch-pid <pid> --exe <path>)\n";
    return 0;
  }

  SnapshotDisplayConfig(snapshot_path);
  HANDLE proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                            FALSE, static_cast<DWORD>(watch_pid));
  if (!proc) return 1;

  WaitForSingleObject(proc, INFINITE);
  DWORD exit_code = 0;
  GetExitCodeProcess(proc, &exit_code);
  CloseHandle(proc);

  if (exit_code != 0) {
    RestorePhysicalDisplayTopology();
    if (!restart_exe.empty()) {
      std::this_thread::sleep_for(std::chrono::seconds(2));
      LaunchProcess(restart_exe);
    }
  }
  return 0;
#else
  (void)snapshot_path;
  (void)restart_exe;
  (void)watch_pid;
  (void)snapshot_only;
  (void)restore_only;
  return 0;
#endif
}
