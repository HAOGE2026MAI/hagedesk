#include "updater/update_platform.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <sddl.h>
#include <aclapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <stdexcept>
#include <thread>

namespace crossdesk::updater {
namespace {
bool service_was_running = false;

std::wstring Wide(const std::string& text) { return fs::u8path(text).wstring(); }

std::wstring Quote(const std::wstring& value) {
  std::wstring result = L"\"";
  unsigned slashes = 0;
  for (wchar_t c : value) {
    if (c == L'\\') { ++slashes; continue; }
    result.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
    slashes = 0;
    result += c;
  }
  result.append(slashes * 2, L'\\');
  return result + L"\"";
}

std::wstring Arguments(const std::vector<std::string>& args) {
  std::wstring result;
  for (const auto& argument : args) {
    if (!result.empty()) result += L' ';
    result += Quote(Wide(argument));
  }
  return result;
}

std::wstring Normalized(const fs::path& path) {
  auto value = fs::weakly_canonical(path).wstring();
  std::transform(value.begin(), value.end(), value.begin(), towlower);
  return value;
}

std::wstring LockName(const fs::path& app) {
  return L"Global\\CrossDeskUpdate-" + Wide(Sha256(fs::path(Normalized(app)).u8string()));
}

bool IsServiceRunning() {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) return false;
  SC_HANDLE service = OpenServiceW(manager, L"HageDeskService", SERVICE_QUERY_STATUS);
  CloseServiceHandle(manager);
  if (!service) return false;
  SERVICE_STATUS_PROCESS status{};
  DWORD bytes = 0;
  const bool running =
      QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                           reinterpret_cast<BYTE*>(&status), sizeof(status), &bytes) &&
      status.dwCurrentState != SERVICE_STOPPED;
  CloseServiceHandle(service);
  return running;
}

bool CanWriteDirectory(const fs::path& dir) {
  const fs::path probe = dir / (L".hagedesk-update-write-test-" + Wide(RandomId()));
  HANDLE handle = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                              nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  CloseHandle(handle);
  return true;
}

DWORD RunHiddenProcess(const std::wstring& command_line, const fs::path& cwd) {
  std::wstring mutable_cmd = command_line;
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                      CREATE_NO_WINDOW, nullptr, cwd.c_str(), &startup, &process)) {
    return DWORD(-1);
  }
  WaitForSingleObject(process.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return code;
}

std::wstring PowerShellSingleQuote(const std::wstring& value) {
  std::wstring out = L"'";
  for (wchar_t c : value) {
    if (c == L'\'') out += L"''";
    else out += c;
  }
  out += L"'";
  return out;
}

void ExtractZipArchive(const fs::path& archive, const fs::path& destination) {
  std::error_code ec;
  fs::create_directories(destination, ec);
  if (ec) throw std::runtime_error("Cannot create update extract directory");

  // Prefer built-in bsdtar (Windows 10 1803+ / Windows 11).
  wchar_t sysdir[MAX_PATH]{};
  std::wstring tar_exe = L"tar.exe";
  if (GetSystemDirectoryW(sysdir, MAX_PATH) > 0) {
    const fs::path candidate = fs::path(sysdir) / L"tar.exe";
    if (fs::is_regular_file(candidate, ec)) tar_exe = candidate.wstring();
  }
  const std::wstring tar_cmd = Quote(tar_exe) + L" -xf " + Quote(archive.wstring()) +
                               L" -C " + Quote(destination.wstring());
  if (RunHiddenProcess(tar_cmd, destination) == 0) return;

  // Fallback to system-anchored PowerShell Expand-Archive if tar.exe is absent or fails.
  fs::path ps_exe;
  if (sysdir[0] != L'\0') {
    const fs::path candidate =
        fs::path(sysdir) / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
    if (fs::is_regular_file(candidate, ec)) ps_exe = candidate;
  }
  if (ps_exe.empty()) {
    throw std::runtime_error("Cannot locate Windows PowerShell for archive extraction");
  }
  const std::wstring ps_cmd =
      Quote(ps_exe.wstring()) +
      L" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command " +
      Quote(L"Expand-Archive -LiteralPath " + PowerShellSingleQuote(archive.wstring()) +
            L" -DestinationPath " + PowerShellSingleQuote(destination.wstring()) + L" -Force");
  const DWORD code = RunHiddenProcess(ps_cmd, destination);
  if (code != 0)
    throw std::runtime_error("Failed to extract portable update archive (code " +
                             std::to_string(code) + ")");
}

void StopService() {
  if (!IsServiceRunning()) {
    service_was_running = false;
    return;
  }
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) throw std::runtime_error("Cannot query HageDesk service");
  SC_HANDLE service = OpenServiceW(manager, L"HageDeskService", SERVICE_STOP | SERVICE_QUERY_STATUS);
  const DWORD error = GetLastError();
  CloseServiceHandle(manager);
  if (!service) {
    if (error == ERROR_SERVICE_DOES_NOT_EXIST) return;
    throw std::runtime_error("Cannot open HageDesk service");
  }
  SERVICE_STATUS_PROCESS status{};
  DWORD bytes = 0;
  if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
      reinterpret_cast<BYTE*>(&status), sizeof(status), &bytes)) {
    CloseServiceHandle(service);
    throw std::runtime_error("Cannot query HageDesk service state");
  }
  service_was_running = status.dwCurrentState == SERVICE_RUNNING ||
                        status.dwCurrentState == SERVICE_START_PENDING;
  SERVICE_STATUS ignored{};
  if (status.dwCurrentState != SERVICE_STOPPED && status.dwCurrentState != SERVICE_STOP_PENDING &&
      !ControlService(service, SERVICE_CONTROL_STOP, &ignored)) {
    CloseServiceHandle(service);
    throw std::runtime_error("Cannot stop HageDesk service");
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < deadline) {
    if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
        reinterpret_cast<BYTE*>(&status), sizeof(status), &bytes)) break;
    if (status.dwCurrentState == SERVICE_STOPPED) {
      CloseServiceHandle(service);
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  CloseServiceHandle(service);
  throw std::runtime_error("HageDesk service did not stop");
}
}  // namespace

fs::path ExecutablePath() {
  wchar_t buffer[32768];
  const DWORD size = GetModuleFileNameW(nullptr, buffer, 32768);
  if (!size || size >= 32768) throw std::runtime_error("Cannot locate executable");
  return fs::path(std::wstring(buffer, size));
}

fs::path HelperPath(const fs::path& application) {
  return application.parent_path() / L"hagedesk_updater.exe";
}

bool SupportedInstallation(const fs::path& application) {
#if defined(CROSSDESK_PORTABLE) && CROSSDESK_PORTABLE
  std::error_code ec;
  return fs::is_regular_file(application, ec) &&
         fs::is_regular_file(HelperPath(application), ec);
#else
  // Only the installer owns this value. Portable/development directories cannot
  // become destinations for an elevated update.
  wchar_t directory[32768];
  DWORD bytes = sizeof(directory);
  const auto read_install_location = [&](const wchar_t* subkey) -> bool {
    bytes = sizeof(directory);
    return RegGetValueW(HKEY_LOCAL_MACHINE, subkey, L"InstallLocation",
                        RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr,
                        directory, &bytes) == ERROR_SUCCESS;
  };
  if (!read_install_location(
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\HageDesk") &&
      !read_install_location(
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\CrossDesk")) {
    return false;
  }
  const auto app_norm = Normalized(application);
  return (Normalized(fs::path(directory) / L"HageDesk.exe") == app_norm ||
          Normalized(fs::path(directory) / L"CrossDesk.exe") == app_norm) &&
         fs::is_regular_file(HelperPath(application));
#endif
}

bool NeedsElevationForInstall(const fs::path& application) {
#if defined(CROSSDESK_PORTABLE) && CROSSDESK_PORTABLE
  if (IsPrivileged()) return false;
  if (IsServiceRunning()) return true;
  return !CanWriteDirectory(application.parent_path());
#else
  (void)application;
  return true;
#endif
}

bool IsPrivileged() {
  SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
  PSID admins = nullptr;
  BOOL member = FALSE;
  if (AllocateAndInitializeSid(&authority, 2, SECURITY_BUILTIN_DOMAIN_RID,
      DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins)) {
    CheckTokenMembership(nullptr, admins, &member);
    FreeSid(admins);
  }
  return member != FALSE;
}

bool CurrentProcessUserSid(std::vector<unsigned char>& buffer) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  DWORD bytes = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
  if (!bytes) {
    CloseHandle(token);
    return false;
  }
  buffer.resize(bytes);
  const BOOL ok = GetTokenInformation(token, TokenUser, buffer.data(), bytes, &bytes);
  CloseHandle(token);
  return ok != FALSE;
}

fs::path PrivateDirectory() {
  PWSTR base = nullptr;
  if (FAILED(SHGetKnownFolderPath(IsPrivileged() ? FOLDERID_ProgramData : FOLDERID_LocalAppData,
      0, nullptr, &base))) throw std::runtime_error("Cannot locate update storage");
  const fs::path directory = fs::path(base) / (L"CrossDesk-update-" + Wide(RandomId()));
  CoTaskMemFree(base);
  std::wstring acl = L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
  std::vector<unsigned char> token_user;
  if (!CurrentProcessUserSid(token_user))
    throw std::runtime_error("Cannot read update owner");
  const PSID user_sid = reinterpret_cast<TOKEN_USER*>(token_user.data())->User.Sid;
  if (!IsWellKnownSid(user_sid, WinBuiltinAdministratorsSid) &&
      !IsWellKnownSid(user_sid, WinLocalSystemSid)) {
    PWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(user_sid, &sid))
      throw std::runtime_error("Cannot format update owner");
    acl += L"(A;OICI;FA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
  }
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1,
      &descriptor, nullptr)) throw std::runtime_error("Cannot protect update storage");
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
  const BOOL created = CreateDirectoryW(directory.c_str(), &attributes);
  LocalFree(descriptor);
  if (!created) throw std::runtime_error("Cannot create private update directory");
  return directory;
}

bool OwnedJobDirectory(const fs::path& job) {
  if (!IsPrivileged()) return true;
  std::vector<unsigned char> token_user;
  const PSID current_sid = CurrentProcessUserSid(token_user)
                               ? reinterpret_cast<TOKEN_USER*>(token_user.data())->User.Sid
                               : nullptr;
  auto trusted_sid = [&](PSID candidate) {
    if (!candidate) return false;
    if (IsWellKnownSid(candidate, WinBuiltinAdministratorsSid) ||
        IsWellKnownSid(candidate, WinLocalSystemSid))
      return true;
    return current_sid && EqualSid(candidate, current_sid) != FALSE;
  };
  PSID owner = nullptr;
  PACL acl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (GetNamedSecurityInfoW(job.c_str(), SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
      &owner, nullptr, &acl, nullptr, &descriptor) != ERROR_SUCCESS) return false;
  bool safe = trusted_sid(owner) && acl;
  for (DWORD i = 0; safe && i < acl->AceCount; ++i) {
    void* raw = nullptr;
    if (!GetAce(acl, i, &raw)) { safe = false; break; }
    const auto ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
    if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE ||
        !trusted_sid(&ace->SidStart))
      safe = false;
  }
  LocalFree(descriptor);
  return safe;
}

void Launch(const fs::path& executable, const std::vector<std::string>& arguments) {
  auto command = Quote(executable.wstring()) + L" " + Arguments(arguments);
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  const auto cwd = executable.parent_path();
  if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
      CREATE_NO_WINDOW, nullptr, cwd.c_str(), &startup, &process))
    throw std::runtime_error("Cannot start update process");
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
}

int Run(const fs::path& executable, const std::vector<std::string>& arguments, bool elevate) {
  const auto parameters = Arguments(arguments);
  const auto cwd = executable.parent_path();
  SHELLEXECUTEINFOW execution{sizeof(execution)};
  execution.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
  execution.lpVerb = elevate ? L"runas" : L"open";
  execution.lpFile = executable.c_str();
  execution.lpParameters = parameters.c_str();
  execution.lpDirectory = cwd.c_str();
  execution.nShow = SW_HIDE;
  if (!ShellExecuteExW(&execution) || !execution.hProcess)
    throw std::runtime_error("Installation authorization was cancelled or could not start");
  WaitForSingleObject(execution.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(execution.hProcess, &code);
  CloseHandle(execution.hProcess);
  return static_cast<int>(code);
}

int RunElevated(const fs::path& executable, const fs::path& job) {
  return Run(executable, {"--install", job.u8string()}, true);
}

void WaitForApplicationExit(const fs::path& application) {
  StopService();
  const auto expected = Normalized(application);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
  do {
    bool running = false;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot enumerate application processes");
    PROCESSENTRY32W entry{sizeof(entry)};
    if (Process32FirstW(snapshot, &entry)) do {
      if (_wcsicmp(entry.szExeFile, application.filename().c_str()) != 0) continue;
      HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                                   FALSE, entry.th32ProcessID);
      if (!process) { running = true; continue; }
      wchar_t image[32768];
      DWORD size = 32768;
      if (!QueryFullProcessImageNameW(process, 0, image, &size)) running = true;
      else if (Normalized(fs::path(std::wstring(image, size))) == expected &&
               WaitForSingleObject(process, 0) == WAIT_TIMEOUT) running = true;
      CloseHandle(process);
    } while (Process32NextW(snapshot, &entry));
    CloseHandle(snapshot);
    if (!running) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  } while (std::chrono::steady_clock::now() < deadline);
  throw std::runtime_error("HageDesk is still running in this or another session");
}

void InstallPackage(const fs::path& package, const fs::path& application) {
  auto ext = package.extension().wstring();
  std::transform(ext.begin(), ext.end(), ext.begin(), towlower);
  if (ext == L".zip") {
    const fs::path extract_dir = package.parent_path() / L"extracted";
    ExtractZipArchive(package, extract_dir);

    const std::wstring app_name = application.filename().wstring();
    fs::path payload_root;
    std::error_code ec;
    if (fs::is_regular_file(extract_dir / app_name, ec) ||
        fs::is_regular_file(extract_dir / L"HageDesk.exe", ec)) {
      payload_root = extract_dir;
    } else {
      for (const auto& entry : fs::directory_iterator(extract_dir, ec)) {
        if (entry.is_directory(ec) &&
            (fs::is_regular_file(entry.path() / app_name, ec) ||
             fs::is_regular_file(entry.path() / L"HageDesk.exe", ec))) {
          payload_root = entry.path();
          break;
        }
      }
    }
    if (payload_root.empty())
      throw std::runtime_error("Portable update archive does not contain HageDesk.exe");

    const fs::path install_dir = application.parent_path();
    auto has_reparse_point = [](const fs::path& p) -> bool {
      const DWORD attrs = GetFileAttributesW(p.c_str());
      return attrs != INVALID_FILE_ATTRIBUTES &&
             (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    };
    auto reject_reparse_chain = [&](const fs::path& root, const fs::path& rel) {
      if (has_reparse_point(root)) {
        throw std::runtime_error("Refusing to update through a reparse point directory");
      }
      fs::path cur = root;
      for (const auto& part : rel) {
        if (part == L".." || part.is_absolute()) {
          throw std::runtime_error("Invalid relative path in update archive");
        }
        cur /= part;
        if (has_reparse_point(cur)) {
          throw std::runtime_error("Refusing to overwrite reparse point in install directory");
        }
      }
    };
    if (has_reparse_point(install_dir) || has_reparse_point(payload_root)) {
      throw std::runtime_error("Refusing to update through a reparse point");
    }
    // Best-effort cleanup of stale .old files from any prior locked swap.
    for (const auto& entry : fs::directory_iterator(install_dir, ec)) {
      if (!has_reparse_point(entry.path()) && entry.is_regular_file(ec) &&
          entry.path().extension() == L".old") {
        std::error_code remove_ec;
        fs::remove(entry.path(), remove_ec);
      }
    }

    std::wstring norm_install_prefix = Normalized(install_dir);
    if (!norm_install_prefix.empty() && norm_install_prefix.back() != L'\\' &&
        norm_install_prefix.back() != L'/') {
      norm_install_prefix.push_back(L'\\');
    }
    for (const auto& entry : fs::recursive_directory_iterator(
             payload_root, fs::directory_options::none)) {
      if (entry.is_symlink(ec) || has_reparse_point(entry.path())) {
        throw std::runtime_error("Refusing to extract symlink/reparse point from update archive");
      }
      const fs::path rel = fs::relative(entry.path(), payload_root, ec);
      if (ec || rel.empty() || rel.is_absolute()) {
        throw std::runtime_error("Invalid entry path in update archive");
      }
      for (const auto& part : rel) {
        if (part == L".." || part == L".") {
          throw std::runtime_error("Path traversal detected in update archive");
        }
      }
      auto first = rel.begin()->wstring();
      std::transform(first.begin(), first.end(), first.begin(), towlower);
      // Never touch user data or logs directories during portable upgrades.
      if (first == L"data" || first == L"logs") continue;

      const fs::path target = install_dir / rel;
      const std::wstring norm_target = Normalized(target);
      if (norm_target.rfind(norm_install_prefix, 0) != 0) {
        throw std::runtime_error("Update target escapes install directory");
      }
      reject_reparse_chain(install_dir, rel);

      if (entry.is_directory(ec)) {
        fs::create_directories(target, ec);
        if (has_reparse_point(target)) {
          throw std::runtime_error("Refusing to write into reparse point directory");
        }
        continue;
      }
      if (!entry.is_regular_file(ec)) continue;
      fs::create_directories(target.parent_path(), ec);
      reject_reparse_chain(install_dir, rel);

      bool copied = false;
      std::error_code last_ec;
      for (int attempt = 0; attempt < 15 && !copied; ++attempt) {
        last_ec.clear();
        if (has_reparse_point(target)) {
          throw std::runtime_error("Refusing to overwrite reparse point target");
        }
        if (fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing, last_ec)) {
          copied = true;
          break;
        }
        // Windows allows renaming a running executable/DLL on the same volume.
        if (attempt >= 2 && fs::exists(target, ec)) {
          const fs::path backup = target.wstring() + L".old";
          if (has_reparse_point(backup)) {
            throw std::runtime_error("Refusing to replace reparse point backup path");
          }
          if (MoveFileExW(target.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            last_ec.clear();
            if (fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing, last_ec)) {
              copied = true;
              break;
            }
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (!copied) {
        throw std::runtime_error("Failed to replace " + rel.u8string() + ": " + last_ec.message());
      }
    }
    return;
  }

  // NSIS requires /D to be the final argument, without quotes around its value.
  std::wstring command = Quote(package.wstring()) + L" /S /CROSSDESK_UPDATE /D=" +
                         application.parent_path().wstring();
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  const auto cwd = package.parent_path();
  if (!CreateProcessW(package.c_str(), command.data(), nullptr, nullptr, FALSE,
      CREATE_NO_WINDOW, nullptr, cwd.c_str(), &startup, &process))
    throw std::runtime_error("Cannot start HageDesk installer");
  WaitForSingleObject(process.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  if (code != 0) throw std::runtime_error("HageDesk installer failed: " + std::to_string(code));
}

void RestoreServices() {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) return;
  SC_HANDLE service = OpenServiceW(manager, L"HageDeskService",
                                   SERVICE_START | SERVICE_QUERY_CONFIG);
  if (service) {
    bool should_start = service_was_running;
    if (!should_start) {
      DWORD needed = 0;
      QueryServiceConfigW(service, nullptr, 0, &needed);
      if (needed > 0 && needed <= 65536) {
        std::vector<BYTE> buf(needed);
        auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
        if (QueryServiceConfigW(service, cfg, needed, &needed)) {
          should_start = cfg->dwStartType == SERVICE_AUTO_START;
        }
      }
    }
    if (should_start) StartServiceW(service, 0, nullptr);
    CloseServiceHandle(service);
  }
  CloseServiceHandle(manager);
}

std::vector<std::string> RestartArguments() { return {}; }
void Restart(const fs::path& application, const std::vector<std::string>&) {
  Launch(application, {});
}

std::shared_ptr<void> PinHelper(const fs::path& helper) {
  HANDLE handle = CreateFileW(helper.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot lock update helper");
  return {handle, [](void* value) { CloseHandle(value); }};
}

MaintenanceLock::MaintenanceLock(const fs::path& application) {
  HANDLE mutex = CreateMutexExW(nullptr, LockName(application).c_str(), 0, SYNCHRONIZE);
  const DWORD error = GetLastError();
  if (!mutex || error == ERROR_ALREADY_EXISTS) {
    if (mutex) CloseHandle(mutex);
    throw std::runtime_error("An update is already running");
  }
  handle_ = reinterpret_cast<std::intptr_t>(mutex);
}
MaintenanceLock::~MaintenanceLock() {
  if (handle_ != -1) CloseHandle(reinterpret_cast<HANDLE>(handle_));
}
bool MaintenanceActive(const fs::path& application) {
  HANDLE mutex = OpenMutexW(SYNCHRONIZE, FALSE, LockName(application).c_str());
  if (mutex) { CloseHandle(mutex); return true; }
  return GetLastError() != ERROR_FILE_NOT_FOUND;
}
}  // namespace crossdesk::updater
