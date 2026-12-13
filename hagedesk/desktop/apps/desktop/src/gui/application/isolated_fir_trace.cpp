#include "application/isolated_fir_trace.h"
#include "application/minirtc_timeline_writer.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <WS2tcpip.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace crossdesk::isolated_fir_trace {
namespace {

using SendToFn = int(WSAAPI*)(SOCKET, const char*, int, int, const sockaddr*, int);
using WsaSendToFn = int(WSAAPI*)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD,
                                const sockaddr*, int, LPWSAOVERLAPPED,
                                LPWSAOVERLAPPED_COMPLETION_ROUTINE);
SendToFn original_send_to = nullptr;
WsaSendToFn original_wsa_send_to = nullptr;

int64_t WallUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

int64_t SteadyUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct TraceState {
  std::mutex write_mutex;
  std::ofstream output;
  crossdesk::TimelineJsonlRecorder timeline;
  std::atomic<bool> active{false};
  std::atomic<uint64_t> event_index{0};
};
TraceState* state = nullptr;

bool FindFir(const uint8_t* data, size_t size, uint32_t& sender_ssrc,
             uint32_t& media_ssrc, uint32_t& fir_seq) {
  if (!data) return false;
  size_t offset = 0;
  while (offset + 8 <= size) {
    if (data[offset] >> 6 != 2) return false;
    const uint8_t feedback = data[offset] & 31;
    const uint8_t type = data[offset + 1];
    const size_t block_size =
        (static_cast<size_t>((data[offset + 2] << 8) | data[offset + 3]) + 1) * 4;
    if (block_size < 8 || offset + block_size > size) return false;
    if (type == 206 && feedback == 4) {
      sender_ssrc = (uint32_t(data[offset + 4]) << 24) |
                    (uint32_t(data[offset + 5]) << 16) |
                    (uint32_t(data[offset + 6]) << 8) | data[offset + 7];
      media_ssrc = 0;
      fir_seq = 0;
      if (block_size >= 20 && offset + 20 <= size) {
        media_ssrc = (uint32_t(data[offset + 12]) << 24) |
                     (uint32_t(data[offset + 13]) << 16) |
                     (uint32_t(data[offset + 14]) << 8) | data[offset + 15];
        fir_seq = data[offset + 16];
      }
      return true;
    }
    offset += block_size;
  }
  return false;
}

void Log(SOCKET socket, const sockaddr* to, int to_len, uint32_t sender_ssrc,
         uint32_t media_ssrc, uint32_t fir_seq, int socket_result) {
  if (!state || !state->active.load(std::memory_order_acquire)) return;
  std::lock_guard lock(state->write_mutex);
  if (!state->output) return;
  char destination[INET6_ADDRSTRLEN] = {};
  int destination_port = 0;
  if (to && to_len >= static_cast<int>(sizeof(sockaddr_in)) &&
      to->sa_family == AF_INET) {
    const auto* address = reinterpret_cast<const sockaddr_in*>(to);
    InetNtopA(AF_INET, const_cast<IN_ADDR*>(&address->sin_addr), destination,
              sizeof(destination));
    destination_port = ntohs(address->sin_port);
  }
  int source_port = 0;
  sockaddr_in local{};
  int local_size = sizeof(local);
  if (getsockname(socket, reinterpret_cast<sockaddr*>(&local), &local_size) == 0) {
    source_port = ntohs(local.sin_port);
  }
  state->output << "{\"event\":\"fir_sent\",\"event_index\":"
                << state->event_index.fetch_add(1)
                << ",\"wall_us\":" << WallUs()
                << ",\"steady_us\":" << SteadyUs()
                << ",\"sender_ssrc\":" << sender_ssrc
                << ",\"media_ssrc\":" << media_ssrc
                << ",\"fir_seq\":" << fir_seq
                << ",\"destination\":\"" << destination << "\""
                << ",\"destination_port\":" << destination_port
                << ",\"source_port\":" << source_port
                << ",\"socket_result\":" << socket_result << "}\n";
  state->output.flush();
}

int WSAAPI HookedSendTo(SOCKET socket, const char* data, int length, int flags,
                        const sockaddr* to, int to_len) {
  if (!original_send_to || !data || length <= 0) {
    WSASetLastError(WSAEFAULT);
    return SOCKET_ERROR;
  }
  uint32_t sender_ssrc = 0;
  uint32_t media_ssrc = 0;
  uint32_t fir_seq = 0;
  const bool fir = FindFir(reinterpret_cast<const uint8_t*>(data), length,
                           sender_ssrc, media_ssrc, fir_seq);
  const int result = original_send_to(socket, data, length, flags, to, to_len);
  if (fir && result != SOCKET_ERROR) {
    Log(socket, to, to_len, sender_ssrc, media_ssrc, fir_seq, result);
  }
  return result;
}

int WSAAPI HookedWsaSendTo(SOCKET socket, LPWSABUF buffers, DWORD count,
                           LPDWORD sent, DWORD flags, const sockaddr* to, int to_len,
                           LPWSAOVERLAPPED overlapped,
                           LPWSAOVERLAPPED_COMPLETION_ROUTINE completion) {
  if (!original_wsa_send_to) {
    WSASetLastError(WSAEFAULT);
    return SOCKET_ERROR;
  }
  size_t length = 0;
  for (DWORD i = 0; buffers && i < count; ++i) length += buffers[i].len;
  std::vector<uint8_t> joined;
  const uint8_t* data = count == 1 && buffers
      ? reinterpret_cast<const uint8_t*>(buffers[0].buf) : nullptr;
  if (!data && length > 0 && length <= 65535) {
    joined.reserve(length);
    for (DWORD i = 0; i < count; ++i)
      joined.insert(joined.end(), buffers[i].buf, buffers[i].buf + buffers[i].len);
    data = joined.data();
  }
  uint32_t sender_ssrc = 0;
  uint32_t media_ssrc = 0;
  uint32_t fir_seq = 0;
  const bool fir =
      data && FindFir(data, length, sender_ssrc, media_ssrc, fir_seq);
  const int result = original_wsa_send_to(socket, buffers, count, sent, flags, to,
                                          to_len, overlapped, completion);
  if (fir && result == 0) {
    Log(socket, to, to_len, sender_ssrc, media_ssrc, fir_seq, result);
  }
  return result;
}

bool PatchImport(const char* function_name, void* replacement, void** original) {
  auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
  if (!base) return false;
  const auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  const auto entry = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!entry.VirtualAddress) return false;
  auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + entry.VirtualAddress);
  for (; descriptor->Name; ++descriptor) {
    if (_stricmp(reinterpret_cast<const char*>(base + descriptor->Name), "WS2_32.dll") != 0)
      continue;
    auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->OriginalFirstThunk);
    auto* addresses = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);
    for (; names->u1.AddressOfData; ++names, ++addresses) {
      if (names->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
      const auto* named = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
          base + names->u1.AddressOfData);
      if (std::strcmp(function_name, named->Name) != 0) continue;
      DWORD old_protect = 0;
      if (!VirtualProtect(addresses, sizeof(*addresses), PAGE_READWRITE, &old_protect))
        return false;
      *original = reinterpret_cast<void*>(addresses->u1.Function);
      addresses->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
      DWORD ignored = 0;
      VirtualProtect(addresses, sizeof(*addresses), old_protect, &ignored);
      return true;
    }
  }
  return false;
}

void RestoreImport(const char* function_name, void* replacement, void* original) {
  if (!original) return;
  auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
  if (!base) return;
  const auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  const auto entry = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + entry.VirtualAddress);
  for (; descriptor->Name; ++descriptor) {
    if (_stricmp(reinterpret_cast<const char*>(base + descriptor->Name), "WS2_32.dll") != 0)
      continue;
    auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->OriginalFirstThunk);
    auto* addresses = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);
    for (; names->u1.AddressOfData; ++names, ++addresses) {
      if (names->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
      const auto* named = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
          base + names->u1.AddressOfData);
      if (std::strcmp(function_name, named->Name) != 0) continue;
      if (reinterpret_cast<void*>(addresses->u1.Function) != replacement) return;
      DWORD old_protect = 0;
      if (!VirtualProtect(addresses, sizeof(*addresses), PAGE_READWRITE, &old_protect))
        return;
      addresses->u1.Function = reinterpret_cast<ULONG_PTR>(original);
      DWORD ignored = 0;
      VirtualProtect(addresses, sizeof(*addresses), old_protect, &ignored);
      return;
    }
  }
}

struct ShutdownOnExit {
  ~ShutdownOnExit() { Shutdown(); }
} shutdown_on_exit;

}  // namespace

bool Install(const std::filesystem::path& out_dir) {
  if (state) return false;
  auto* next = new TraceState;
  std::filesystem::create_directories(out_dir);
  next->output.open(out_dir / "fir-events.jsonl", std::ios::binary | std::ios::trunc);
  if (!next->output) {
    delete next;
    return false;
  }
  const bool send_to = PatchImport("sendto", reinterpret_cast<void*>(&HookedSendTo),
                                   reinterpret_cast<void**>(&original_send_to));
  const bool wsa_send_to = PatchImport("WSASendTo", reinterpret_cast<void*>(&HookedWsaSendTo),
                                       reinterpret_cast<void**>(&original_wsa_send_to));
  if (!send_to && !wsa_send_to) {
    next->output.close();
    delete next;
    return false;
  }
  next->timeline.Open(out_dir / "ctrl-timeline.jsonl");
  state = next;
  state->active.store(true, std::memory_order_release);
  return true;
}

void Shutdown() {
  if (!state) return;
  state->active.store(false, std::memory_order_release);
  RestoreImport("sendto", reinterpret_cast<void*>(&HookedSendTo), original_send_to);
  RestoreImport("WSASendTo", reinterpret_cast<void*>(&HookedWsaSendTo), original_wsa_send_to);
  original_send_to = nullptr;
  original_wsa_send_to = nullptr;
  state->timeline.Close();
  state->output.close();
  delete state;
  state = nullptr;
}

}  // namespace crossdesk::isolated_fir_trace
#else
namespace crossdesk::isolated_fir_trace {
bool Install(const std::filesystem::path&) { return false; }
void Shutdown() {}
}  // namespace crossdesk::isolated_fir_trace
#endif
