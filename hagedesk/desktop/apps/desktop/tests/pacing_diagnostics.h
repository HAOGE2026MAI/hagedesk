#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <winsock2.h>
#include <minirtc.h>

namespace crossdesk {
class DxgiNv12Frames;
class DxgiNv12Frame;
}

namespace pacing_diag {

struct Config {
  std::string mode = "none";
  int frame_period = 30;
  int packet_stride = 5;
  int packet_offset = 2;
  int max_frames = 60;
  int run_seconds = 20;
  bool drop_rtx = false;
  int burst_on_frames = 0;
  int burst_off_frames = 60;
  int burst_on_ms = 0;
  int burst_off_ms = 10000;
  uint64_t seed = 0;
  int drop_pct = 0;
  int corrupt_bytes = 4;
};

Config ReadFaultConfig();
void PrintFaultConfig(const Config& config);

// Process-local IAT instrumentation. It never changes system filtering or another process.
class FaultInjector {
 public:
  static FaultInjector& Instance();
  bool Install(const Config& config, const std::filesystem::path& out_dir);
  void Shutdown();
  struct Counters {
    uint64_t media_packets = 0;
    uint64_t targeted_packets = 0;
    uint64_t dropped = 0;
    uint64_t rtx_dropped = 0;
    uint64_t reordered = 0;
    uint64_t corrupted = 0;
    uint64_t targeted_frames = 0;
    uint64_t overlapped_skips = 0;
  };
  Counters counters() const;

 private:
  friend int HandleMediaPacket(SOCKET socket, const uint8_t* bytes, size_t size,
                               const sockaddr* to, int to_len,
                               std::vector<uint8_t>* modified_packet);
  friend void HandleAfterSend();
  FaultInjector() = default;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

class ImageCapture {
 public:
  bool enabled() const { return enabled_; }
  void Init(const std::filesystem::path& out_dir);
  std::string SaveDecoded(const MiniRtcVideoFrame& frame);
  std::string SaveRenderedRgb(uint64_t sequence, int64_t capture_us,
                              const std::vector<uint8_t>& rgb, int width, int height);
  int64_t last_capture_us() const { return last_capture_us_.load(); }

 private:
  bool enabled_ = false;
  std::filesystem::path out_dir_;
  std::atomic<uint64_t> decoded_sequence_{0};
  std::atomic<int64_t> last_capture_us_{0};
  std::mutex write_mutex_;
};

class SyntheticSource {
 public:
  SyntheticSource();
  ~SyntheticSource();
  SyntheticSource(SyntheticSource&&) noexcept;
  SyntheticSource& operator=(SyntheticSource&&) noexcept;
  SyntheticSource(const SyntheticSource&) = delete;
  SyntheticSource& operator=(const SyntheticSource&) = delete;
  bool Init(const std::filesystem::path& out_dir);
  // Sends one deterministic 2560x1440 NV12 frame and records its exact source crop.
  int SendNext(MiniRtcPeerPtr* peer, const std::string& remote);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

bool ReadEnvFlag(const char* name);
int64_t MonotonicWallUs();

}  // namespace pacing_diag
