#ifndef CROSSDESK_GUI_MINIRTC_TIMELINE_WRITER_H_
#define CROSSDESK_GUI_MINIRTC_TIMELINE_WRITER_H_

#include <minirtc.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace crossdesk {

class TimelineJsonlRecorder {
 public:
  TimelineJsonlRecorder() = default;
  ~TimelineJsonlRecorder() { Close(); }

  bool Open(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (open_) return true;
    std::error_code ec;
    if (!path.parent_path().empty()) {
      std::filesystem::create_directories(path.parent_path(), ec);
    }
    file_.open(path, std::ios::binary | std::ios::trunc);
    if (!file_) return false;
    open_ = true;
    event_count_ = 0;
    MiniRtcSetTimelineCallback(&TimelineJsonlRecorder::OnEvent, this);
    return true;
  }

  void Close() {
    MiniRtcSetTimelineCallback(nullptr, nullptr);
    std::lock_guard<std::mutex> lock(mutex_);
    if (open_) {
      file_.flush();
      file_.close();
      open_ = false;
    }
  }

  static const char* StageName(int32_t stage) {
    switch (stage) {
      case kMiniRtcTimelineHostFirRecv:
        return "host_fir_recv";
      case kMiniRtcTimelineHostAdmission:
        return "host_admission";
      case kMiniRtcTimelineHostEncodeEnd:
        return "host_encode_end";
      case kMiniRtcTimelineHostPacketFirst:
        return "host_pkt_first";
      case kMiniRtcTimelineHostPacketLast:
        return "host_pkt_last";
      case kMiniRtcTimelineRouteChange:
        return "route_change";
      case kMiniRtcTimelineCtrlFirReq:
        return "ctrl_fir_req";
      case kMiniRtcTimelineCtrlReassemblyComplete:
        return "ctrl_reassembly";
      case kMiniRtcTimelineCtrlDecodeResult:
        return "ctrl_decode";
      case kMiniRtcTimelineHostRtpSample:
        return "host_rtp_sample";
      case kMiniRtcTimelineCtrlRtpSample:
        return "ctrl_rtp_sample";
      case kMiniRtcTimelineCtrlRtcpRrSent:
        return "ctrl_rtcp_rr_sent";
      case kMiniRtcTimelineHostRtcpRrRecv:
        return "host_rtcp_rr_recv";
      default:
        return "unknown";
    }
  }

 private:
  static void OnEvent(const MiniRtcTimelineEvent* ev, void* user_data) {
    if (!ev || !user_data) return;
    static_cast<TimelineJsonlRecorder*>(user_data)->Write(*ev);
  }

  void Write(const MiniRtcTimelineEvent& ev) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_ || !file_) return;
    char safe_channel[65];
    size_t out_i = 0;
    for (size_t i = 0; i < sizeof(ev.channel) && ev.channel[i] != '\0'; ++i) {
      const unsigned char c = static_cast<unsigned char>(ev.channel[i]);
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
          c == ':') {
        safe_channel[out_i++] = static_cast<char>(c);
      } else {
        safe_channel[out_i++] = '_';
      }
    }
    safe_channel[out_i] = '\0';
    char buf[384];
    const int n = std::snprintf(
        buf, sizeof(buf),
        "{\"idx\":%llu,\"stage\":%d,\"name\":\"%s\",\"status\":%d,"
        "\"steady_us\":%lld,\"wall_us\":%lld,\"ssrc\":%u,\"rtp_ts\":%u,"
        "\"seq\":%u,\"bytes\":%u,\"aux0\":%d,\"aux1\":%d,\"flags\":%u,"
        "\"channel\":\"%s\"}\n",
        static_cast<unsigned long long>(event_count_++), ev.stage,
        StageName(ev.stage), ev.status,
        static_cast<long long>(ev.steady_us),
        static_cast<long long>(ev.wall_us), ev.ssrc, ev.rtp_timestamp,
        ev.seq_nr, ev.bytes, ev.aux0, ev.aux1, ev.flags, safe_channel);
    if (n > 0) {
      file_.write(buf, static_cast<std::streamsize>(n));
      if (ev.stage == kMiniRtcTimelineHostFirRecv ||
          ev.stage == kMiniRtcTimelineHostEncodeEnd ||
          ev.stage == kMiniRtcTimelineCtrlFirReq ||
          ev.stage == kMiniRtcTimelineCtrlReassemblyComplete ||
          ev.stage == kMiniRtcTimelineRouteChange || (event_count_ % 32) == 0) {
        file_.flush();
      }
    }
  }

  std::mutex mutex_;
  std::ofstream file_;
  bool open_ = false;
  uint64_t event_count_ = 0;
};

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_MINIRTC_TIMELINE_WRITER_H_
