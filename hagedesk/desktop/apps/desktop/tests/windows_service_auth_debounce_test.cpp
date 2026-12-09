#include <Windows.h>

#include <iostream>

#include "desktop_transition_policy.h"
#include "session_helper_shared.h"

#undef NDEBUG
#include <cassert>

namespace {

void TestTransientAvailabilityDebounce() {
  using crossdesk::kWindowsServiceTransientGraceMs;
  using crossdesk::WindowsServiceAvailabilityDebounce;

  WindowsServiceAvailabilityDebounce debounce;

  // Service never available yet: never suppress unavailable status.
  assert(!debounce.HoldAvailableOnTransientError(
      /*was_available=*/false, /*status_ok=*/true, /*now_available=*/false,
      /*is_transient_error=*/true, /*now_tick=*/1000));

  // Previously available + non-transient error (e.g. session mismatch / stopped):
  // report immediately.
  assert(!debounce.HoldAvailableOnTransientError(
      true, true, false, /*is_transient_error=*/false, 1000));

  // Previously available + invalid JSON: report immediately.
  assert(!debounce.HoldAvailableOnTransientError(
      true, /*status_ok=*/false, false, false, 1000));

  // Previously available + brief transient pipe timeout: hold during grace window.
  assert(debounce.HoldAvailableOnTransientError(true, true, false, true, 1000));
  assert(debounce.HoldAvailableOnTransientError(true, true, false, true, 2500));
  assert(debounce.HoldAvailableOnTransientError(
      true, true, false, true, 1000 + kWindowsServiceTransientGraceMs - 1));

  // Recovery clears grace timer so a future brief glitch gets a full window.
  assert(!debounce.HoldAvailableOnTransientError(true, true, true, false, 3500));
  assert(debounce.HoldAvailableOnTransientError(true, true, false, true, 5000));
  assert(debounce.HoldAvailableOnTransientError(
      true, true, false, true, 5000 + kWindowsServiceTransientGraceMs - 1));

  // Persistent transient errors past the grace window stop suppressing.
  assert(!debounce.HoldAvailableOnTransientError(
      true, true, false, true, 5000 + kWindowsServiceTransientGraceMs));

  // 32-bit SDL_GetTicks wraparound safety.
  debounce.Reset();
  const uint32_t near_wrap = 0xFFFFF800u;
  assert(debounce.HoldAvailableOnTransientError(true, true, false, true,
                                                near_wrap));
  assert(debounce.HoldAvailableOnTransientError(true, true, false, true,
                                                near_wrap + 1000u));
  assert(!debounce.HoldAvailableOnTransientError(
      true, true, false, true, near_wrap + kWindowsServiceTransientGraceMs));
}

void TestTrustedServicePidCheck() {
  // Invalid and current non-service user PID must never match.
  assert(!crossdesk::IsRunningTrustedServicePid(0));
  assert(!crossdesk::IsRunningTrustedServicePid(GetCurrentProcessId()));

  // If HageDeskService is running on this machine, verify unelevated SCM lookup
  // succeeds and matches its live Session 0 PID.
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (manager) {
    SC_HANDLE service =
        OpenServiceW(manager, L"HageDeskService", SERVICE_QUERY_STATUS);
    if (service) {
      SERVICE_STATUS_PROCESS status{};
      DWORD needed = 0;
      if (QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                               reinterpret_cast<LPBYTE>(&status),
                               sizeof(status), &needed) &&
          status.dwCurrentState == SERVICE_RUNNING && status.dwProcessId != 0) {
        assert(crossdesk::IsRunningTrustedServicePid(status.dwProcessId));
        assert(!crossdesk::IsRunningTrustedServicePid(status.dwProcessId + 1));

        // Even if ProcessIdToSessionId fails with ERROR_ACCESS_DENIED for an
        // unelevated caller querying the SYSTEM service, SCM PID verification
        // must still recognize the running trusted service.
        DWORD session_id = 0xFFFFFFFF;
        if (!ProcessIdToSessionId(status.dwProcessId, &session_id)) {
          assert(GetLastError() == ERROR_ACCESS_DENIED);
          assert(crossdesk::IsRunningTrustedServicePid(status.dwProcessId));
        }
      }
      CloseServiceHandle(service);
    }
    CloseServiceHandle(manager);
  }
}

}  // namespace

int main() {
  TestTransientAvailabilityDebounce();
  TestTrustedServicePidCheck();
  std::cout << "windows_service_auth_debounce_test: ALL PASSED\n";
  return 0;
}
