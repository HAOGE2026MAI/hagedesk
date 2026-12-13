#include "pacing_diagnostics.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <WS2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include <d3d11.h>
#include <wrl/client.h>
#include <libyuv.h>

#include "platform/windows/screen_capturer/dxgi_nv12_frames.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBIW_WINDOWS_UTF8
#include "thumbnail/stb_image_write.h"

namespace pacing_diag {

std::atomic<uint64_t> overlapped_skips{0};
int HandleMediaPacket(SOCKET socket, const uint8_t* bytes, size_t size,
                      const sockaddr* to, int to_len,
                      std::vector<uint8_t>* modified_packet);
void HandleAfterSend();

namespace {

std::string Env(const char* name) {
  char value[256]{};
  size_t size = 0;
  return getenv_s(&size, value, sizeof(value), name) == 0 ? value : "";
}

int EnvInt(const char* name, int fallback, int min, int max) {
  const auto text = Env(name);
  if (text.empty()) return fallback;
  char* end = nullptr;
  const long value = std::strtol(text.c_str(), &end, 10);
  if (!end || *end || value < min || value > max) return fallback;
  return static_cast<int>(value);
}

uint64_t EnvUInt64(const char* name, uint64_t fallback) {
  const auto text = Env(name);
  if (text.empty()) return fallback;
  char* end = nullptr;
  const unsigned long long value = std::strtoull(text.c_str(), &end, 10);
  if (!end || *end) return fallback;
  return static_cast<uint64_t>(value);
}

uint64_t SplitMix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ULL;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
  return x ^ (x >> 31);
}

bool FileExists(const std::filesystem::path& path) {
  return GetFileAttributesW(path.wstring().c_str()) != INVALID_FILE_ATTRIBUTES;
}

int64_t EpochUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

struct PacketInfo {
  bool valid = false;
  uint8_t payload_type = 0;
  uint16_t sequence = 0;
  uint32_t rtp_timestamp = 0;
  uint32_t ssrc = 0;
  bool marker = false;
  size_t header_size = 0;
  uint16_t original_sequence = 0;
};

PacketInfo ParseRtp(const uint8_t* data, size_t size) {
  PacketInfo info;
  if (!data || size < 12) return info;
  size_t rtp_base = 0;
  if ((data[0] >> 6) == 2) {
    rtp_base = 0;
  } else if (data[0] >= 0x40 && data[0] <= 0x7F && size >= 16) {
    // RFC 5766 TURN ChannelData framing (4-byte header before RTP).
    const size_t chan_len = (static_cast<size_t>(data[2]) << 8) | data[3];
    if (4 + chan_len <= size && (data[4] >> 6) == 2) {
      rtp_base = 4;
    } else {
      return info;
    }
  } else if (size >= 24 && data[0] == 0x00 && data[1] == 0x16 &&
             data[4] == 0x21 && data[5] == 0x12 && data[6] == 0xA4 &&
             data[7] == 0x42) {
    // RFC 5766 STUN Send Indication (walk attributes to DATA = 0x0013).
    const size_t msg_len = (static_cast<size_t>(data[2]) << 8) | data[3];
    const size_t limit = std::min(size, 20 + msg_len);
    size_t pos = 20;
    bool found = false;
    while (pos + 4 <= limit) {
      const uint16_t attr_type = (static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1];
      const uint16_t attr_len = (static_cast<uint16_t>(data[pos + 2]) << 8) | data[pos + 3];
      if (pos + 4 + attr_len > limit) break;
      if (attr_type == 0x0013 && attr_len >= 12 && (data[pos + 4] >> 6) == 2) {
        rtp_base = pos + 4;
        found = true;
        break;
      }
      pos += 4 + ((static_cast<size_t>(attr_len) + 3) & ~size_t(3));
    }
    if (!found) return info;
  } else {
    return info;
  }

  const uint8_t* rtp = data + rtp_base;
  const size_t rtp_size = size - rtp_base;
  if (rtp_size < 12 || (rtp[0] >> 6) != 2) return info;
  const uint8_t cc = rtp[0] & 15;
  const uint8_t payload_type = rtp[1] & 127;
  size_t offset = 12 + static_cast<size_t>(cc) * 4;
  if (rtp_size < offset || (payload_type != 101 && payload_type != 126)) return info;
  if (rtp[0] & 16) {
    if (rtp_size < offset + 4) return info;
    const size_t words = (static_cast<size_t>(rtp[offset + 2]) << 8) | rtp[offset + 3];
    offset += 4 + words * 4;
    if (offset > rtp_size) return info;
  }
  info.valid = true;
  info.payload_type = rtp[1] & 127;
  info.sequence = (static_cast<uint16_t>(rtp[2]) << 8) | rtp[3];
  info.rtp_timestamp = (uint32_t(rtp[4]) << 24) | (uint32_t(rtp[5]) << 16) |
                       (uint32_t(rtp[6]) << 8) | rtp[7];
  info.ssrc = (uint32_t(rtp[8]) << 24) | (uint32_t(rtp[9]) << 16) |
              (uint32_t(rtp[10]) << 8) | rtp[11];
  info.marker = (rtp[1] & 128) != 0;
  info.header_size = rtp_base + offset;
  if (payload_type == 126 && rtp_size >= offset + 2) {
    info.original_sequence =
        (static_cast<uint16_t>(rtp[offset]) << 8) | rtp[offset + 1];
  }
  return info;
}

struct PendingPacket {
  bool valid = false;
  SOCKET socket = 0;
  std::vector<uint8_t> bytes;
  sockaddr_storage destination{};
  int destination_size = 0;
  uint64_t frame_index = 0;
  uint64_t packet_index = 0;
  uint16_t sequence = 0;
  uint32_t rtp_timestamp = 0;
  uint32_t ssrc = 0;
};

using SendToFn = int (WSAAPI*)(SOCKET, const char*, int, int, const sockaddr*, int);
using WsaSendToFn = int (WSAAPI*)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD,
                                const sockaddr*, int, LPWSAOVERLAPPED,
                                LPWSAOVERLAPPED_COMPLETION_ROUTINE);
SendToFn OriginalSendTo = nullptr;
WsaSendToFn OriginalWsaSendTo = nullptr;

int WSAAPI HookedSendTo(SOCKET socket, const char* data, int length, int flags,
                        const sockaddr* to, int to_len) {
  if (!OriginalSendTo || !data || length <= 0) {
    WSASetLastError(WSAEFAULT);
    return SOCKET_ERROR;
  }
  std::vector<uint8_t> modified;
  const int action = HandleMediaPacket(socket, reinterpret_cast<const uint8_t*>(data),
                                       static_cast<size_t>(length), to, to_len,
                                       &modified);
  if (action == 1) return length;
  const char* send_ptr =
      (action == 2 && !modified.empty())
          ? reinterpret_cast<const char*>(modified.data())
          : data;
  const int send_len =
      (action == 2 && !modified.empty()) ? static_cast<int>(modified.size())
                                         : length;
  const int result = OriginalSendTo(socket, send_ptr, send_len, flags, to, to_len);
  HandleAfterSend();
  return (action == 2 && result != SOCKET_ERROR) ? length : result;
}

int WSAAPI HookedWsaSendTo(SOCKET socket, LPWSABUF buffers, DWORD count,
                           LPDWORD sent, DWORD flags, const sockaddr* to, int to_len,
                           LPWSAOVERLAPPED overlapped,
                           LPWSAOVERLAPPED_COMPLETION_ROUTINE completion) {
  if (!OriginalWsaSendTo) {
    WSASetLastError(WSAEFAULT);
    return SOCKET_ERROR;
  }
  if (overlapped || completion) {
    // Do not fake completion for asynchronous sends; make the limitation visible.
    struct OverlapSkip { std::atomic<uint64_t>* value; };
    ++pacing_diag::overlapped_skips;
    return OriginalWsaSendTo(socket, buffers, count, sent, flags, to, to_len,
                             overlapped, completion);
  }
  size_t length = 0;
  for (DWORD i = 0; buffers && i < count; ++i) length += buffers[i].len;
  if (length == 0 || length > 65535) {
    return OriginalWsaSendTo(socket, buffers, count, sent, flags, to, to_len,
                             overlapped, completion);
  }
  std::vector<uint8_t> joined;
  const uint8_t* data = count == 1 && buffers
      ? reinterpret_cast<const uint8_t*>(buffers[0].buf) : nullptr;
  if (!data) {
    joined.reserve(length);
    for (DWORD i = 0; i < count; ++i)
      joined.insert(joined.end(), buffers[i].buf, buffers[i].buf + buffers[i].len);
    data = joined.data();
  }
  std::vector<uint8_t> modified;
  const int action = HandleMediaPacket(socket, data, length, to, to_len, &modified);
  if (action == 1) {
    if (sent) *sent = static_cast<DWORD>(length);
    return 0;
  }
  if (action == 2 && !modified.empty()) {
    WSABUF mod_buf{static_cast<ULONG>(modified.size()),
                   reinterpret_cast<CHAR*>(modified.data())};
    const int result = OriginalWsaSendTo(socket, &mod_buf, 1, sent, flags, to,
                                         to_len, overlapped, completion);
    HandleAfterSend();
    return result;
  }
  const int result = OriginalWsaSendTo(socket, buffers, count, sent, flags, to, to_len,
                                        overlapped, completion);
  HandleAfterSend();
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
      const bool is_ordinal = IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) != 0;
      const uint16_t wanted_ordinal = std::strcmp(function_name, "sendto") == 0 ? 20 : 0;
      if (is_ordinal) {
        if (!wanted_ordinal || IMAGE_ORDINAL(names->u1.Ordinal) != wanted_ordinal) continue;
      } else {
        if (wanted_ordinal) continue;
        const auto* import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
            base + names->u1.AddressOfData);
        if (std::strcmp(reinterpret_cast<const char*>(import->Name), function_name) != 0)
          continue;
      }
      DWORD old = 0;
      if (!VirtualProtect(&addresses->u1.Function, sizeof(addresses->u1.Function),
                          PAGE_READWRITE, &old)) return false;
      *original = reinterpret_cast<void*>(addresses->u1.Function);
      addresses->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
      VirtualProtect(&addresses->u1.Function, sizeof(addresses->u1.Function), old, &old);
      FlushInstructionCache(GetCurrentProcess(), &addresses->u1.Function,
                            sizeof(addresses->u1.Function));
      return true;
    }
  }
  return false;
}

void RestoreImport(const char* function_name, void* replacement, void* original) {
  void* ignored = nullptr;
  if (original) PatchImport(function_name, original, &ignored);
  (void)replacement;
}

std::string JsonString(const std::string& input) {
  std::string out = "\"";
  for (const char c : input) {
    if (c == '\\' || c == '"') out += '\\';
    if (static_cast<unsigned char>(c) >= 0x20) out += c;
  }
  return out + '"';
}

std::string SafeName(int64_t value) {
  return std::to_string(value);
}

void ConvertNv12Preview(const uint8_t* nv12, int width, int height,
                        std::vector<uint8_t>* rgb) {
  constexpr int kPreviewWidth = 320;
  constexpr int kPreviewHeight = 180;
  rgb->resize(kPreviewWidth * kPreviewHeight * 3);
  const int step_x = std::max(1, width / kPreviewWidth);
  const int step_y = std::max(1, height / kPreviewHeight);
  const uint8_t* uv = nv12 + static_cast<size_t>(width) * height;
  for (int y = 0; y < kPreviewHeight; ++y) {
    const int sy = std::min(height - 1, y * step_y);
    for (int x = 0; x < kPreviewWidth; ++x) {
      const int sx = std::min(width - 1, x * step_x);
      const int yy = std::max(0, static_cast<int>(nv12[static_cast<size_t>(sy) * width + sx]) - 16);
      const size_t ui = static_cast<size_t>(sy / 2) * width + (sx / 2) * 2;
      const int u = static_cast<int>(uv[ui]) - 128;
      const int v = static_cast<int>(uv[ui + 1]) - 128;
      const size_t out = (static_cast<size_t>(y) * kPreviewWidth + x) * 3;
      (*rgb)[out] = static_cast<uint8_t>(std::clamp((298 * yy + 409 * v + 128) >> 8, 0, 255));
      (*rgb)[out + 1] = static_cast<uint8_t>(std::clamp((298 * yy - 100 * u - 208 * v + 128) >> 8, 0, 255));
      (*rgb)[out + 2] = static_cast<uint8_t>(std::clamp((298 * yy + 516 * u + 128) >> 8, 0, 255));
    }
  }
}

void ConvertRgbPreview(const std::vector<uint8_t>& rgb, int width, int height,
                       std::vector<uint8_t>* preview) {
  constexpr int kPreviewWidth = 320;
  constexpr int kPreviewHeight = 180;
  preview->resize(kPreviewWidth * kPreviewHeight * 3);
  const int step_x = std::max(1, width / kPreviewWidth);
  const int step_y = std::max(1, height / kPreviewHeight);
  for (int y = 0; y < kPreviewHeight; ++y) {
    const int sy = std::min(height - 1, y * step_y);
    for (int x = 0; x < kPreviewWidth; ++x) {
      const int sx = std::min(width - 1, x * step_x);
      const size_t src = (static_cast<size_t>(sy) * width + sx) * 3;
      const size_t dst = (static_cast<size_t>(y) * kPreviewWidth + x) * 3;
      std::copy_n(rgb.data() + src, 3, preview->data() + dst);
    }
  }
}

}  // namespace

Config ReadFaultConfig() {
  Config config;
  config.mode = Env("HAGEDESK_FAULT_MODE");
  if (config.mode.empty()) config.mode = "none";
  config.frame_period = EnvInt("HAGEDESK_FAULT_PERIOD_FRAMES", 30, 1, 100000);
  config.packet_stride = EnvInt("HAGEDESK_FAULT_PACKET_STRIDE", 5, 1, 100000);
  config.packet_offset = EnvInt("HAGEDESK_FAULT_PACKET_OFFSET", 2, 0, 99999);
  config.max_frames = EnvInt("HAGEDESK_FAULT_MAX_FRAMES", 60, 1, 100000);
  config.run_seconds = EnvInt("HAGEDESK_FAULT_RUN_SECONDS", 20, 3, 180);
  config.drop_rtx = ReadEnvFlag("HAGEDESK_FAULT_DROP_RTX");
  config.burst_on_frames = EnvInt("HAGEDESK_FAULT_BURST_ON_FRAMES", 0, 0, 100000);
  config.burst_off_frames = EnvInt("HAGEDESK_FAULT_BURST_OFF_FRAMES", 60, 1, 100000);
  config.burst_on_ms = EnvInt("HAGEDESK_FAULT_BURST_ON_MS", 0, 0, 600000);
  config.burst_off_ms = EnvInt("HAGEDESK_FAULT_BURST_OFF_MS", 10000, 1, 3600000);
  config.seed = EnvUInt64("HAGEDESK_FAULT_SEED", 0);
  config.drop_pct = EnvInt("HAGEDESK_FAULT_DROP_PCT", 0, 0, 100);
  config.corrupt_bytes = EnvInt("HAGEDESK_FAULT_CORRUPT_BYTES", 4, 1, 64);
  if (config.packet_offset >= config.packet_stride) config.packet_offset = 0;
  return config;
}

void PrintFaultConfig(const Config& config) {
  std::printf("PACE_FAULT_CONFIG mode=%s period_frames=%d packet_stride=%d packet_offset=%d max_frames=%d run_seconds=%d drop_rtx=%d burst_on_frames=%d burst_off_frames=%d burst_on_ms=%d burst_off_ms=%d seed=%llu drop_pct=%d corrupt_bytes=%d\n",
              config.mode.c_str(), config.frame_period, config.packet_stride,
              config.packet_offset, config.max_frames, config.run_seconds,
              config.drop_rtx ? 1 : 0, config.burst_on_frames,
              config.burst_off_frames, config.burst_on_ms, config.burst_off_ms,
              static_cast<unsigned long long>(config.seed), config.drop_pct,
              config.corrupt_bytes);
}

bool ReadEnvFlag(const char* name) {
  const auto value = Env(name);
  return value == "1" || _stricmp(value.c_str(), "true") == 0;
}

int64_t MonotonicWallUs() { return EpochUs(); }

struct FaultInjector::Impl {
  struct Event {
    int64_t wall_us = 0;
    const char* action = "";
    uint64_t frame_index = 0;
    uint64_t packet_index = 0;
    uint32_t rtp_timestamp = 0;
    uint32_t ssrc = 0;
    uint16_t sequence = 0;
    size_t bytes = 0;
    int socket_result = 0;
    uint16_t original_sequence = 0;
  };
  struct DroppedSequence {
    uint64_t frame_index = 0;
    uint64_t packet_index = 0;
    uint32_t rtp_timestamp = 0;
    uint32_t ssrc = 0;
  };
  Config config;
  std::filesystem::path out_dir;
  bool installed = false;
  bool sendto_patched = false;
  bool wsasendto_patched = false;
  mutable std::mutex mutex;
  Counters stats;
  bool armed_seen = false;
  std::chrono::steady_clock::time_point armed_at{};
  uint32_t current_rtp = 0;
  uint64_t current_frame = 0;
  uint64_t packet_index = 0;
  uint64_t targeted_frames = 0;
  bool target_counted_current = false;
  uint64_t next_frame_index = 0;
  std::unordered_map<uint32_t, uint64_t> frame_indices;
  std::unordered_map<uint32_t, uint64_t> packets_per_frame;
  std::unordered_set<uint32_t> counted_target_frames;
  std::unordered_map<uint16_t, DroppedSequence> dropped_sequences;
  PendingPacket pending;
  std::vector<Event> events;

  bool Armed() {
    if (!armed_seen && FileExists(out_dir / "fault.arm")) {
      armed_seen = true;
      armed_at = std::chrono::steady_clock::now();
      current_frame = 0;
      packet_index = 0;
      current_rtp = 0;
      frame_indices.clear();
      packets_per_frame.clear();
      counted_target_frames.clear();
      dropped_sequences.clear();
      next_frame_index = 0;
    }
    return armed_seen;
  }

  void Record(Event event) {
    if (events.size() < 200000) events.push_back(std::move(event));
  }

  int Observe(SOCKET socket, const uint8_t* data, size_t size,
              const sockaddr* to, int to_len,
              std::vector<uint8_t>* modified_packet) {
    const auto packet = ParseRtp(data, size);
    if (!packet.valid) return 0;
    std::lock_guard lock(mutex);
    ++stats.media_packets;
    if (packet.payload_type == 126) {
      if (config.mode == "drop" && config.drop_rtx && Armed()) {
        const auto original = dropped_sequences.find(packet.original_sequence);
        if (original != dropped_sequences.end()) {
          ++stats.targeted_packets;
          ++stats.dropped;
          ++stats.rtx_dropped;
          Event event{EpochUs(), "drop_rtx", original->second.frame_index,
                      original->second.packet_index, original->second.rtp_timestamp,
                      original->second.ssrc, packet.sequence, size, 0};
          event.original_sequence = packet.original_sequence;
          Record(std::move(event));
          return 1;
        }
      }
      return 0;
    }
    if (!Armed() || targeted_frames >= static_cast<uint64_t>(config.max_frames)) return 0;
    const auto [frame_it, inserted] = frame_indices.emplace(packet.rtp_timestamp, next_frame_index);
    if (inserted) ++next_frame_index;
    const auto frame_index = frame_it->second;
    current_rtp = packet.rtp_timestamp;
    current_frame = frame_index;
    const auto packet_index_in_frame = packets_per_frame[packet.rtp_timestamp]++;
    packet_index = packet_index_in_frame;
    bool target_frame = false;
    bool target_packet = false;
    if (config.seed > 0 && config.drop_pct > 0) {
      const bool in_window =
          config.frame_period <= 1 ||
          (frame_index % static_cast<uint64_t>(config.frame_period)) == 0;
      const uint64_t h = SplitMix64(
          config.seed ^ (frame_index * 0x9E3779B97F4A7C15ULL) ^
          (packet_index_in_frame * 0xBF58476D1CE4E5B9ULL));
      target_frame = in_window;
      target_packet =
          in_window &&
          (h % 100ULL) < static_cast<uint64_t>(config.drop_pct);
    } else if (config.seed > 0 && config.burst_on_ms <= 0 &&
               config.burst_on_frames <= 0) {
      const uint64_t period =
          static_cast<uint64_t>(std::max(1, config.frame_period));
      const uint64_t bucket = frame_index / period;
      const uint64_t h =
          SplitMix64(config.seed ^ (bucket * 0x9E3779B97F4A7C15ULL));
      const uint64_t picked_frame = bucket * period + (h % period);
      const uint64_t stride =
          static_cast<uint64_t>(std::max(1, config.packet_stride));
      const uint64_t picked_offset = (h >> 16) % stride;
      target_frame = (frame_index == picked_frame);
      target_packet = (packet_index_in_frame % stride) == picked_offset;
    } else {
      if (config.burst_on_ms > 0) {
        const auto cycle =
            static_cast<int64_t>(config.burst_on_ms + config.burst_off_ms);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - armed_at)
                .count();
        const int64_t jitter =
            config.seed > 0 && config.burst_off_ms > 1
                ? static_cast<int64_t>(
                      SplitMix64(config.seed ^
                                 static_cast<uint64_t>(elapsed / cycle)) %
                      static_cast<uint64_t>(config.burst_off_ms / 2 + 1))
                : 0;
        target_frame = ((elapsed + jitter) % cycle) < config.burst_on_ms;
      } else if (config.burst_on_frames > 0) {
        target_frame =
            frame_index % static_cast<uint64_t>(config.burst_on_frames +
                                                config.burst_off_frames) <
            static_cast<uint64_t>(config.burst_on_frames);
      } else {
        target_frame =
            frame_index % static_cast<uint64_t>(config.frame_period) == 0;
      }
      target_packet =
          packet_index_in_frame % static_cast<uint64_t>(config.packet_stride) ==
          static_cast<uint64_t>(config.packet_offset);
    }
    if (!target_frame || !target_packet) return 0;
    if (counted_target_frames.insert(packet.rtp_timestamp).second) ++targeted_frames;
    ++stats.targeted_packets;
    stats.targeted_frames = targeted_frames;
    if (config.mode == "corrupt" && modified_packet &&
        packet.payload_type == 101 && size > packet.header_size + 28) {
      modified_packet->assign(data, data + size);
      const size_t min_off = packet.header_size + 20;
      const size_t start =
          size > 48 ? std::max(min_off, size - 32) : min_off;
      const size_t n = std::min<size_t>(
          static_cast<size_t>(std::max(1, config.corrupt_bytes)), size - start);
      for (size_t i = 0; i < n; ++i) {
        (*modified_packet)[start + i] ^= static_cast<uint8_t>(0x5Au + i);
      }
      ++stats.corrupted;
      Record({EpochUs(), "corrupt", frame_index, packet_index_in_frame,
              packet.rtp_timestamp, packet.ssrc, packet.sequence, size, 0});
      return 2;
    }
    if (config.mode == "drop") {
      ++stats.dropped;
      dropped_sequences[packet.sequence] =
          {frame_index, packet_index_in_frame, packet.rtp_timestamp, packet.ssrc};
      Record({EpochUs(), "drop", frame_index, packet_index_in_frame,
              packet.rtp_timestamp, packet.ssrc, packet.sequence, size, 0});
      return 1;
    }
    if (config.mode == "reorder") {
      FlushPending();
      pending.valid = true;
      pending.socket = socket;
      pending.bytes.assign(data, data + size);
      if (to && to_len <= static_cast<int>(sizeof(pending.destination))) {
        std::memcpy(&pending.destination, to, to_len);
        pending.destination_size = to_len;
      } else {
        pending.destination_size = 0;
      }
      pending.frame_index = frame_index;
      pending.packet_index = packet_index_in_frame;
      pending.sequence = packet.sequence;
      pending.rtp_timestamp = packet.rtp_timestamp;
      pending.ssrc = packet.ssrc;
      ++stats.reordered;
      Record({EpochUs(), "hold", frame_index, packet_index_in_frame,
              packet.rtp_timestamp, packet.ssrc, packet.sequence, size, 0});
      return 1;
    }
    return 0;
  }

  void FlushPending() {
    if (!pending.valid) return;
    int result = SOCKET_ERROR;
    if (pending.destination_size > 0 && OriginalSendTo) {
      result = OriginalSendTo(pending.socket,
          reinterpret_cast<const char*>(pending.bytes.data()),
          static_cast<int>(pending.bytes.size()), 0,
          reinterpret_cast<const sockaddr*>(&pending.destination),
          pending.destination_size);
    }
    Record({EpochUs(), "release", pending.frame_index, pending.packet_index,
            pending.rtp_timestamp, pending.ssrc, pending.sequence,
            pending.bytes.size(), result});
    pending.valid = false;
    pending.bytes.clear();
  }

  void Save() {
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    std::ofstream jsonl(out_dir / "injection-events.jsonl", std::ios::binary | std::ios::trunc);
    for (const auto& event : events) {
      jsonl << "{\"wall_us\":" << event.wall_us
            << ",\"action\":\"" << event.action << "\""
            << ",\"frame_index\":" << event.frame_index
            << ",\"packet_index\":" << event.packet_index
            << ",\"rtp_timestamp\":" << event.rtp_timestamp
            << ",\"ssrc\":" << event.ssrc
            << ",\"sequence\":" << event.sequence
            << ",\"original_sequence\":" << event.original_sequence
            << ",\"bytes\":" << event.bytes
            << ",\"socket_result\":" << event.socket_result << "}\n";
    }
    std::ofstream summary(out_dir / "injection-summary.json", std::ios::binary | std::ios::trunc);
    summary << "{\"mode\":" << JsonString(config.mode)
            << ",\"burst_on_frames\":" << config.burst_on_frames
            << ",\"burst_off_frames\":" << config.burst_off_frames
            << ",\"burst_on_ms\":" << config.burst_on_ms
            << ",\"burst_off_ms\":" << config.burst_off_ms
            << ",\"drop_rtx\":" << (config.drop_rtx ? "true" : "false")
            << ",\"seed\":" << config.seed
            << ",\"drop_pct\":" << config.drop_pct
            << ",\"corrupt_bytes\":" << config.corrupt_bytes
            << ",\"armed\":" << (armed_seen ? "true" : "false")
            << ",\"media_packets\":" << stats.media_packets
            << ",\"distinct_media_frames\":" << frame_indices.size()
            << ",\"targeted_packets\":" << stats.targeted_packets
            << ",\"targeted_frames\":" << stats.targeted_frames
            << ",\"dropped\":" << stats.dropped
            << ",\"rtx_dropped\":" << stats.rtx_dropped
            << ",\"reordered\":" << stats.reordered
            << ",\"corrupted\":" << stats.corrupted
            << ",\"overlapped_skips\":" << overlapped_skips.load() << "}\n";
  }
};

FaultInjector& FaultInjector::Instance() {
  static FaultInjector instance;
  return instance;
}

int HandleMediaPacket(SOCKET socket, const uint8_t* bytes, size_t size,
                      const sockaddr* to, int to_len,
                      std::vector<uint8_t>* modified_packet) {
  auto& injector = FaultInjector::Instance();
  if (!injector.impl_ || !injector.impl_->installed) return 0;
  return injector.impl_->Observe(socket, bytes, size, to, to_len, modified_packet);
}

void HandleAfterSend() {
  auto& injector = FaultInjector::Instance();
  if (!injector.impl_ || !injector.impl_->installed ||
      injector.impl_->config.mode != "reorder") return;
  std::lock_guard lock(injector.impl_->mutex);
  injector.impl_->FlushPending();
}

bool FaultInjector::Install(const Config& config, const std::filesystem::path& out_dir) {
  if (impl_ || config.mode == "none") return config.mode == "none";
  auto impl = std::make_unique<Impl>();
  impl->config = config;
  impl->out_dir = out_dir;
  std::filesystem::create_directories(out_dir);
  impl->sendto_patched = PatchImport("sendto", reinterpret_cast<void*>(&HookedSendTo),
                                     reinterpret_cast<void**>(&OriginalSendTo));
  impl->wsasendto_patched = PatchImport("WSASendTo", reinterpret_cast<void*>(&HookedWsaSendTo),
                                        reinterpret_cast<void**>(&OriginalWsaSendTo));
  if (!impl->sendto_patched && !impl->wsasendto_patched) return false;
  impl->installed = true;
  impl_ = std::move(impl);
  std::printf("PACE_FAULT_HOOK sendto=%d WSASendTo=%d\n", impl_->sendto_patched, impl_->wsasendto_patched);
  return true;
}

FaultInjector::Counters FaultInjector::counters() const {
  if (!impl_) return {};
  std::lock_guard lock(impl_->mutex);
  auto result = impl_->stats;
  result.overlapped_skips = overlapped_skips.load();
  return result;
}

void FaultInjector::Shutdown() {
  if (!impl_) return;
  {
    std::lock_guard lock(impl_->mutex);
    impl_->FlushPending();
  }
  impl_->Save();
  const auto c = counters();
  std::printf("PACE_FAULT_SUMMARY mode=%s media_packets=%llu distinct_media_frames=%llu targeted_packets=%llu targeted_frames=%llu dropped=%llu reordered=%llu corrupted=%llu overlapped_skips=%llu\n",
              impl_->config.mode.c_str(),
              static_cast<unsigned long long>(c.media_packets),
              static_cast<unsigned long long>(impl_->frame_indices.size()),
              static_cast<unsigned long long>(c.targeted_packets),
              static_cast<unsigned long long>(c.targeted_frames),
              static_cast<unsigned long long>(c.dropped),
              static_cast<unsigned long long>(c.reordered),
              static_cast<unsigned long long>(c.corrupted),
              static_cast<unsigned long long>(c.overlapped_skips));
  RestoreImport("sendto", reinterpret_cast<void*>(&HookedSendTo), OriginalSendTo);
  RestoreImport("WSASendTo", reinterpret_cast<void*>(&HookedWsaSendTo), OriginalWsaSendTo);
  impl_.reset();
}

void ImageCapture::Init(const std::filesystem::path& out_dir) {
  out_dir_ = out_dir;
  enabled_ = FileExists(out_dir / "image.capture") || ReadEnvFlag("HAGEDESK_IMAGE_CAPTURE");
  if (!enabled_) return;
  std::filesystem::create_directories(out_dir_ / "decoded");
  std::filesystem::create_directories(out_dir_ / "rendered");
  std::printf("PACE_IMAGE_CAPTURE enabled=1 preview=320x180\n");
}

std::string ImageCapture::SaveDecoded(const MiniRtcVideoFrame& frame) {
  last_capture_us_.store(frame.captured_timestamp);
  if (!enabled_ || !FileExists(out_dir_ / "capture.arm") || !frame.native_frame ||
      !frame.native_frame->copy_to_nv12 || frame.width != 2560 || frame.height != 1440)
    return {};
  const size_t bytes = static_cast<size_t>(frame.width) * frame.height * 3 / 2;
  std::vector<uint8_t> nv12(bytes);
  if (frame.native_frame->copy_to_nv12(frame.native_frame->owner, nv12.data(), bytes) != 0) {
    std::printf("PACE_IMAGE_ERROR kind=decode_copy capture_us=%lld\n",
                static_cast<long long>(frame.captured_timestamp));
    return {};
  }
  std::vector<uint8_t> rgb;
  ConvertNv12Preview(nv12.data(), frame.width, frame.height, &rgb);
  const auto sequence = ++decoded_sequence_;
  const auto filename = "d" + std::to_string(sequence) + "_" +
                        std::to_string(frame.captured_timestamp) + ".jpg";
  const auto path = out_dir_ / "decoded" / filename;
  std::lock_guard lock(write_mutex_);
  if (stbi_write_jpg(path.string().c_str(), 320, 180, 3, rgb.data(), 95) == 0) {
    std::printf("PACE_IMAGE_ERROR kind=decode_write capture_us=%lld\n",
                static_cast<long long>(frame.captured_timestamp));
    return {};
  }
  return filename;
}

std::string ImageCapture::SaveRenderedRgb(uint64_t sequence, int64_t capture_us,
                                          const std::vector<uint8_t>& rgb,
                                          int width, int height) {
  if (!enabled_ || !FileExists(out_dir_ / "capture.arm") || width <= 0 || height <= 0 ||
      rgb.size() != static_cast<size_t>(width) * height * 3) return {};
  std::vector<uint8_t> preview;
  ConvertRgbPreview(rgb, width, height, &preview);
  const auto filename = "r" + std::to_string(sequence) + "_" +
                        std::to_string(capture_us) + ".jpg";
  const auto path = out_dir_ / "rendered" / filename;
  std::lock_guard lock(write_mutex_);
  if (stbi_write_jpg(path.string().c_str(), 320, 180, 3, preview.data(), 95) == 0) {
    std::printf("PACE_IMAGE_ERROR kind=render_write capture_us=%lld\n",
                static_cast<long long>(capture_us));
    return {};
  }
  return filename;
}

struct SyntheticSource::Impl {
  static constexpr int kWidth = 2560;
  static constexpr int kHeight = 1440;
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
  std::unique_ptr<crossdesk::DxgiNv12Frames> converter;
  std::vector<uint8_t> tile_bgra;
  std::vector<uint8_t> tile_rgb;
  std::vector<uint8_t> crop;
  std::ofstream sources;
  std::filesystem::path out_dir;
  uint64_t index = 0;
};

SyntheticSource::SyntheticSource() = default;
SyntheticSource::~SyntheticSource() = default;
SyntheticSource::SyntheticSource(SyntheticSource&&) noexcept = default;
SyntheticSource& SyntheticSource::operator=(SyntheticSource&&) noexcept = default;

// Shared renderer declaration from the test file; no source pixels are read from a user's desktop.
void PacingRenderClearTypeDesktopBgra(std::vector<uint8_t>& bgra,
                                      std::vector<uint8_t>& rgb_gt,
                                      int w, int h, int frame_idx);

bool SyntheticSource::Init(const std::filesystem::path& out_dir) {
  impl_ = std::make_unique<Impl>();
  impl_->out_dir = out_dir;
  std::filesystem::create_directories(out_dir / "source");
  D3D_FEATURE_LEVEL level{};
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, &impl_->device, &level,
                               &impl_->context))) return false;
  PacingRenderClearTypeDesktopBgra(impl_->tile_bgra, impl_->tile_rgb, Impl::kWidth,
                                   Impl::kHeight * 2, 2);
  {
    std::ofstream raw(out_dir / "source" / "source_tile.bgra",
                      std::ios::binary | std::ios::trunc);
    raw.write(reinterpret_cast<const char*>(impl_->tile_bgra.data()), impl_->tile_bgra.size());
    if (!raw) return false;
  }
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = Impl::kWidth;
  desc.Height = Impl::kHeight;
  desc.MipLevels = desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  if (FAILED(impl_->device->CreateTexture2D(&desc, nullptr, &impl_->texture))) return false;
  impl_->converter = std::make_unique<crossdesk::DxgiNv12Frames>(impl_->device.Get());
  impl_->crop.resize(static_cast<size_t>(Impl::kWidth) * Impl::kHeight * 4);
  impl_->sources.open(out_dir / "source" / "sources.csv", std::ios::binary | std::ios::trunc);
  impl_->sources << "wall_us,capture_us,source_index,offset_y\n";
  std::printf("PACE_SYNTHETIC_SOURCE width=2560 height=1440 tile_height=2880\n");
  return true;
}

int SyntheticSource::SendNext(MiniRtcPeerPtr* peer, const std::string& remote) {
  if (!impl_ || !peer || remote.empty()) return -1;
  const int offset = static_cast<int>((impl_->index * 8) % Impl::kHeight);
  for (int y = 0; y < Impl::kHeight; ++y) {
    const auto* src = impl_->tile_bgra.data() +
        (static_cast<size_t>(offset + y) * Impl::kWidth) * 4;
    std::memcpy(impl_->crop.data() + static_cast<size_t>(y) * Impl::kWidth * 4,
                src, Impl::kWidth * 4);
  }
  impl_->context->UpdateSubresource(impl_->texture.Get(), 0, nullptr,
                                    impl_->crop.data(), Impl::kWidth * 4, 0);
  auto converted = impl_->converter->Convert(impl_->texture.Get());
  if (!converted) return -1;
  MiniRtcVideoFrame frame{};
  frame.native_frame = converted->Descriptor();
  frame.width = Impl::kWidth;
  frame.height = Impl::kHeight;
  frame.size = static_cast<size_t>(Impl::kWidth) * Impl::kHeight * 3 / 2;
  frame.captured_timestamp = MiniRtcGetSystemTimeMicros(peer);
  const int result = MiniRtcSendVideoFrameToPeer(peer, &frame, "Display2",
                                                 remote.data(), remote.size());
  impl_->sources << EpochUs() << ',' << frame.captured_timestamp << ',' << impl_->index << ',' << offset << '\n';
  ++impl_->index;
  return result;
}

}  // namespace pacing_diag
