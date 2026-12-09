/*
 * @Author: DI JUNKUN
 * @Date: 2026-04-21
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SESSION_HELPER_SHARED_H_
#define _SESSION_HELPER_SHARED_H_

#include <Windows.h>

#include <cstdint>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

#include "../screen_capturer/secure_desktop_cursor_state.h"

namespace crossdesk {

inline constexpr wchar_t kCrossDeskSessionHelperPipePrefix[] =
    L"\\\\.\\pipe\\CrossDeskSessionHelper-";
inline constexpr wchar_t kCrossDeskSecureInputHelperPipePrefix[] =
    L"\\\\.\\pipe\\CrossDeskSecureInputHelper-";
inline constexpr char kCrossDeskSessionHelperStatusCommand[] = "status";
inline constexpr char kCrossDeskSecureInputKeyboardCommandPrefix[] =
    "keyboard:";
inline constexpr char kCrossDeskSecureInputMouseCommandPrefix[] = "mouse:";
inline constexpr char kCrossDeskRelativeMouseCommandPrefix[] = "relative-mouse:";
// Local IPC flags following legacy mouse flags 0..8. Older helpers reject these
// instead of interpreting a high-resolution delta as a number of notches.
inline constexpr int kServicePreciseWheelVertical = 9;
inline constexpr int kServicePreciseWheelHorizontal = 10;
inline constexpr char kCrossDeskSecureInputCaptureCommandPrefix[] = "capture:";
inline constexpr char kCrossDeskSecureInputCaptureStartCommandPrefix[] =
    "capture-start:";
inline constexpr char kCrossDeskSecureInputCaptureStopCommand[] =
    "capture-stop";
inline constexpr DWORD kCrossDeskSecureInputPipeBufferBytes = 16 * 1024 * 1024;
inline constexpr wchar_t kCrossDeskSecureDesktopFrameMappingPrefix[] =
    L"Global\\CrossDeskSecureDesktopFrame-";
inline constexpr wchar_t kCrossDeskSecureDesktopFrameReadyEventPrefix[] =
    L"Global\\CrossDeskSecureDesktopFrameReady-";
inline constexpr uint32_t kCrossDeskSecureDesktopFrameMagic = 0x50444358;
// Version 3 distinguishes embedded, hidden and unavailable cursor states.
// The GUI and local session helper must be deployed together.
inline constexpr uint32_t kCrossDeskSecureDesktopFrameVersion = 3;

#pragma pack(push, 1)
struct CrossDeskSecureDesktopFrameHeader {
  uint32_t magic;
  uint32_t version;
  int32_t left;
  int32_t top;
  uint32_t width;
  uint32_t height;
  uint32_t payload_size;
  SecureDesktopCursorSnapshot cursor;
};

struct CrossDeskSecureDesktopSharedFrameHeader {
  uint32_t magic;
  uint32_t version;
  volatile uint32_t writing;
  uint32_t sequence;
  int32_t left;
  int32_t top;
  uint32_t width;
  uint32_t height;
  uint32_t payload_size;
  uint32_t buffer_size;
  SecureDesktopCursorSnapshot cursor;
};
#pragma pack(pop)

inline std::wstring GetCrossDeskSessionHelperPipeName(DWORD session_id) {
  return std::wstring(kCrossDeskSessionHelperPipePrefix) +
         std::to_wstring(session_id);
}

inline std::wstring GetCrossDeskSecureInputHelperPipeName(DWORD session_id) {
  return std::wstring(kCrossDeskSecureInputHelperPipePrefix) +
         std::to_wstring(session_id);
}

inline std::wstring GetCrossDeskSecureDesktopFrameMappingName(
    DWORD session_id) {
  return std::wstring(kCrossDeskSecureDesktopFrameMappingPrefix) +
         std::to_wstring(session_id);
}

inline std::wstring GetCrossDeskSecureDesktopFrameReadyEventName(
    DWORD session_id) {
  return std::wstring(kCrossDeskSecureDesktopFrameReadyEventPrefix) +
         std::to_wstring(session_id);
}

struct PipeClientIdentity {
  ULONG pid = 0;
  DWORD session_id = 0xFFFFFFFF;
  bool is_system = false;
  bool is_service_binary = false;
  std::wstring image_path;
};

inline bool IsRunningTrustedServicePid(ULONG pid) {
  if (pid == 0) return false;
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) return false;
  bool matched = false;
  constexpr const wchar_t* kTrustedServiceNames[] = {L"HageDeskService",
                                                     L"CrossDeskService"};
  for (const wchar_t* service_name : kTrustedServiceNames) {
    SC_HANDLE service =
        OpenServiceW(manager, service_name, SERVICE_QUERY_STATUS);
    if (!service) continue;
    SERVICE_STATUS_PROCESS status{};
    DWORD bytes_needed = 0;
    if (QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                             reinterpret_cast<LPBYTE>(&status), sizeof(status),
                             &bytes_needed) &&
        status.dwCurrentState == SERVICE_RUNNING && status.dwProcessId != 0 &&
        status.dwProcessId == pid) {
      matched = true;
    }
    CloseServiceHandle(service);
    if (matched) break;
  }
  CloseServiceHandle(manager);
  return matched;
}

// Authenticate local named-pipe callers by Windows-reported PID, executable
// path inside this installation directory, allowlisted binary name, and
// optional session match (SYSTEM callers in Session 0 are permitted).
inline bool VerifyTrustedPipeClient(
    HANDLE pipe, bool check_session, DWORD expected_session_id,
    PipeClientIdentity* identity_out = nullptr,
    bool allow_system_without_open_process = false) {
  PipeClientIdentity id{};
  auto commit = [&](bool result) {
    if (identity_out) *identity_out = std::move(id);
    return result;
  };
  if (!pipe || pipe == INVALID_HANDLE_VALUE) return commit(false);
  if (!GetNamedPipeClientProcessId(pipe, &id.pid) || id.pid == 0) {
    return commit(false);
  }
  if (!ProcessIdToSessionId(id.pid, &id.session_id)) {
    const DWORD err = GetLastError();
    // Standard-user pipe servers (e.g. session helper) may get
    // ERROR_ACCESS_DENIED from ProcessIdToSessionId() when querying a
    // LocalSystem service process in Session 0. Fall back to kernel/SCM-
    // verified running service PID matching when explicitly allowed.
    if (allow_system_without_open_process && err == ERROR_ACCESS_DENIED &&
        IsRunningTrustedServicePid(id.pid)) {
      id.session_id = 0;
      id.is_system = true;
      id.is_service_binary = true;
      return commit(true);
    }
    return commit(false);
  }

  auto is_token_system = [](HANDLE token) -> bool {
    if (!token) return false;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) return false;
    std::vector<uint8_t> buf(size);
    if (!GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
      return false;
    }
    const PSID sid = reinterpret_cast<const TOKEN_USER*>(buf.data())->User.Sid;
    return IsWellKnownSid(sid, WinLocalSystemSid) != FALSE;
  };

  // Standard-user pipe servers (e.g. session helper) cannot OpenProcess a
  // SYSTEM service client, and OpenThreadToken(OpenAsSelf=TRUE) checks the
  // unelevated process token against the SYSTEM token's DACL (ACCESS_DENIED).
  // Try both OpenAsSelf modes while impersonating, and also support kernel-
  // verified SCM service PID matching in Session 0 below.
  if (ImpersonateNamedPipeClient(pipe)) {
    HANDLE thread_token = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &thread_token) ||
        OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, FALSE,
                        &thread_token)) {
      id.is_system = is_token_system(thread_token);
      CloseHandle(thread_token);
    }
    if (!RevertToSelf()) {
      std::terminate();
    }
  }

  HANDLE process =
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id.pid);
  if (!process) {
    const DWORD err = GetLastError();
    if (allow_system_without_open_process && err == ERROR_ACCESS_DENIED &&
        id.session_id == 0) {
      if (IsRunningTrustedServicePid(id.pid)) {
        id.is_system = true;
        id.is_service_binary = true;
        return commit(true);
      }
      if (id.is_system) {
        return commit(true);
      }
    }
    return commit(false);
  }

  auto query_image = [](HANDLE proc) -> std::wstring {
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(proc, 0, path.data(), &size) || size == 0) {
      return {};
    }
    path.resize(size);
    return path;
  };

  id.image_path = query_image(process);
  const std::wstring self_path = query_image(GetCurrentProcess());

  if (!id.is_system) {
    HANDLE token = nullptr;
    if (OpenProcessToken(process, TOKEN_QUERY, &token)) {
      id.is_system = is_token_system(token);
      CloseHandle(token);
    }
  }
  CloseHandle(process);

  if (id.image_path.empty() || self_path.empty()) return commit(false);

  const std::filesystem::path caller_fs(id.image_path);
  const std::filesystem::path self_fs(self_path);
  const std::wstring caller_dir =
      caller_fs.parent_path().lexically_normal().wstring();
  const std::wstring self_dir =
      self_fs.parent_path().lexically_normal().wstring();
  if (caller_dir.empty() ||
      CompareStringOrdinal(caller_dir.c_str(), -1, self_dir.c_str(), -1,
                           TRUE) != CSTR_EQUAL) {
    return commit(false);
  }

  const std::wstring filename = caller_fs.filename().wstring();
  auto equals_ci = [&](const wchar_t* name) {
    return CompareStringOrdinal(filename.c_str(), -1, name, -1, TRUE) ==
           CSTR_EQUAL;
  };
  id.is_service_binary =
      equals_ci(L"hagedesk_service.exe") || equals_ci(L"crossdesk_service.exe");
  const bool allowed_binary =
      id.is_service_binary || equals_ci(L"HageDesk.exe") ||
      equals_ci(L"CrossDesk.exe") || equals_ci(L"hagedesk_session_helper.exe") ||
      equals_ci(L"crossdesk_session_helper.exe") ||
      equals_ci(L"hagedesk_updater.exe") || equals_ci(L"HageDeskHealthd.exe");
  if (!allowed_binary) return commit(false);

  if (check_session && !id.is_system && id.session_id != expected_session_id) {
    return commit(false);
  }
  return commit(true);
}

}  // namespace crossdesk

#endif
