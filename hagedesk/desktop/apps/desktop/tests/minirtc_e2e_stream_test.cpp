#include <minirtc.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

std::string Base64UrlDecode(const std::string& in) {
  static const int T[256] = {
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,
      52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
      -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
      15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,63,
      -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
      41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
  };
  std::string out;
  int val = 0, valb = -8;
  for (unsigned char c : in) {
    if (c == '=') break;
    int d = (c == '+') ? 62 : (c == '/') ? 63 : T[c];
    if (d == -1) continue;
    val = (val << 6) + d;
    valb += 6;
    if (valb >= 0) {
      out.push_back(char((val >> valb) & 0xFF));
      valb -= 8;
    }
  }
  return out;
}

struct ServerProfile {
  std::string signal_host;
  int signal_port = 9099;
  std::string ca_pem;
  std::string spki_pin;
};

bool LoadServerProfile(const std::string& path, ServerProfile& out) {
  std::ifstream f(path);
  if (!f) return false;
  auto doc = nlohmann::json::parse(f);
  std::string tok = doc.at("config_token").get<std::string>();
  auto pos = tok.find("hagedesk://srv/");
  if (pos == std::string::npos) return false;
  auto outer = nlohmann::json::parse(Base64UrlDecode(tok.substr(pos + 15)));
  auto inner = nlohmann::json::parse(Base64UrlDecode(outer.at("p").get<std::string>()));
  out.signal_host = inner.at("signal_host").get<std::string>();
  out.signal_port = inner.at("signal_port").get<int>();
  out.ca_pem = inner.at("ca_pem").get<std::string>();
  out.spki_pin = inner.value("leaf_spki_pin_hex", "");
  return true;
}

// Generate realistic high-entropy desktop NV12 frame (dense sharp text/UI + moving window)
void FillDesktopNv12(std::vector<uint8_t>& buf, int w, int h, int frame_idx, bool ultra_complex = false) {
  const size_t y_size = static_cast<size_t>(w) * h;
  const size_t uv_size = y_size / 2;
  buf.resize(y_size + uv_size);
  uint8_t* y = buf.data();
  uint8_t* uv = buf.data() + y_size;

  // Deterministic pseudo-random high-frequency pattern (simulates dense code/text/browser/wallpaper)
  for (int r = 0; r < h; ++r) {
    uint8_t* row = y + static_cast<size_t>(r) * w;
    const bool taskbar = r >= h - 48;
    const bool text_band = ((r / 16) % 2 == 0) && ((r % 16) < 11);
    uint32_t seed = static_cast<uint32_t>(r * 2654435761u) ^ (ultra_complex ? static_cast<uint32_t>((frame_idx / 4) * 1013904223u) : 0u);
    for (int c = 0; c < w; ++c) {
      if (taskbar) {
        row[c] = ((c / 40) % 2 == 0) ? 40 : 56;
      } else if (ultra_complex) {
        // Dense sharp high-contrast text/icons across entire 1440p screen -> big IDRs (60-200 KB)
        seed = seed * 1664525u + 1013904223u;
        const bool glyph = text_band && ((c % 9) != 0) && (((seed >> 24) & 7) < 3);
        const uint8_t bg = static_cast<uint8_t>(200 + ((r * 3 + c * 5) & 31));
        row[c] = glyph ? static_cast<uint8_t>(20 + ((seed >> 16) & 40)) : bg;
      } else if (c < 260) {
        row[c] = (text_band && ((c * 7 + r * 13) % 11 < 4)) ? 32 : 240;
      } else {
        bool text_px = text_band && ((c % 140) < 96) && (((c * 19 + r * 31) % 13) < 4);
        row[c] = text_px ? 28 : 246;
      }
    }
  }
  const int box_w = std::min(520, w / 3);
  const int box_h = std::min(300, h / 3);
  const int bx = 280 + ((frame_idx * 23) % std::max(1, w - 300 - box_w));
  const int by = 60 + ((frame_idx * 13) % std::max(1, h - 140 - box_h));
  for (int r = by; r < by + box_h && r < h; ++r) {
    uint8_t* row = y + static_cast<size_t>(r) * w;
    for (int c = bx; c < bx + box_w && c < w; ++c) {
      bool border = (r - by < 28) || (r - by > box_h - 3) || (c - bx < 3) || (c - bx > box_w - 3);
      row[c] = border ? 70 : ((((c - bx) ^ (r - by) ^ (frame_idx * 5)) & 16) ? 210 : 175);
    }
  }
  std::memset(uv, 128, uv_size);
  for (int r = by / 2; r < (by + box_h) / 2 && r < h / 2; ++r) {
    uint8_t* uvr = uv + static_cast<size_t>(r) * w;
    for (int c = (bx & ~1); c < bx + box_w && c + 1 < w; c += 2) {
      uvr[c] = static_cast<uint8_t>(110 + ((r + frame_idx * 3) & 63));
      uvr[c + 1] = static_cast<uint8_t>(90 + ((c + frame_idx * 5) & 63));
    }
  }
}

struct PeerState {
  std::string role;
  std::mutex mtx;
  std::atomic<bool> signal_ok{false};
  std::atomic<bool> connected{false};
  std::string assigned_identity;
  std::string remote_peer_id;
  std::atomic<int> traversal_mode{MiniRtcTraversalUnknown};
  std::atomic<int> video_frames_received{0};
  std::atomic<int> native_nv12_frames{0};
  std::atomic<int> native_yuv444_frames{0};
  std::atomic<int> last_w{0};
  std::atomic<int> last_h{0};
  std::atomic<int64_t> first_frame_ms{0};
  std::atomic<int64_t> last_frame_ms{0};
  std::atomic<int64_t> max_gap_ms{0};
  std::atomic<int> data_received{0};
  MiniRtcNetTrafficStats last_stats{};
  Clock::time_point connect_time;
};

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             Clock::now().time_since_epoch())
      .count();
}

std::atomic<bool> g_saw_198_18_candidate{false};
std::atomic<int> g_max_budget_retry_attempt{0};

void OnLog(const MiniRtcLogRecord* rec, void*) {
  if (!rec || !rec->message) return;
  if (rec->level < MiniRtcLogInfo) return;
  const char* lvl = "INFO";
  if (rec->level == MiniRtcLogWarn) lvl = "WARN";
  else if (rec->level >= MiniRtcLogError) lvl = "ERR ";
  std::string msg(rec->message, rec->message_size);
  // The resolver reports the fake-IP it worked around; only candidates count.
  const bool resolver_note = msg.find("ICE server [") == 0;
  if (!resolver_note &&
      (msg.find("198.18.") != std::string::npos ||
       msg.find("198.19.") != std::string::npos)) {
    g_saw_198_18_candidate.store(true);
  }
  if (auto pos = msg.find("Keyframe budget retry:"); pos != std::string::npos) {
    if (auto apos = msg.find("attempt=", pos); apos != std::string::npos) {
      int att = std::atoi(msg.c_str() + apos + 8);
      int cur = g_max_budget_retry_attempt.load();
      while (att > cur && !g_max_budget_retry_attempt.compare_exchange_weak(cur, att)) {}
    }
  }
  // Keep output focused on transport/video/codec/ICE diagnostics
  const char* log_all = std::getenv("HD_E2E_LOGALL");
  if ((log_all && *log_all && std::strcmp(log_all, "0") != 0) ||
      rec->level >= MiniRtcLogWarn ||
      msg.find("Selected ICE") != std::string::npos ||
      msg.find("ICE local address") != std::string::npos ||
      msg.find("198.18.") != std::string::npos ||
      msg.find("Traversal") != std::string::npos ||
      msg.find("Use video") != std::string::npos ||
      msg.find("Decoded video gap") != std::string::npos ||
      msg.find("Keyframe") != std::string::npos ||
      msg.find("keyframe") != std::string::npos ||
      msg.find("Adaptive resolution") != std::string::npos ||
      msg.find("BWE") != std::string::npos ||
      msg.find("HEVC") != std::string::npos ||
      msg.find("WMF") != std::string::npos ||
      msg.find("NVENC") != std::string::npos ||
      msg.find("Media Foundation") != std::string::npos ||
      msg.find("ICE state") != std::string::npos ||
      msg.find("DTLS") != std::string::npos) {
    std::fprintf(stderr, "[MiniRTC][%s] %s\n", lvl, msg.c_str());
  }
}

void OnSignalStatus(MiniRtcSignalStatus status, const char* peer_id, size_t len, void* ud) {
  auto* st = static_cast<PeerState*>(ud);
  std::string id(peer_id ? peer_id : "", peer_id ? len : 0);
  if (status == MiniRtcSignalConnected) {
    std::lock_guard<std::mutex> lk(st->mtx);
    if (!id.empty() && st->assigned_identity.find('@') == std::string::npos)
      st->assigned_identity = id;
    st->signal_ok.store(true);
  } else {
    std::printf("[%s] SignalStatus=%d\n", st->role.c_str(), (int)status);
  }
}

void OnConnStatus(MiniRtcConnectionStatus status, const char* remote_id, size_t len, void* ud) {
  auto* st = static_cast<PeerState*>(ud);
  std::string rid(remote_id ? remote_id : "", remote_id ? len : 0);
  if (status == MiniRtcConnectionConnected) {
    std::lock_guard<std::mutex> lk(st->mtx);
    st->remote_peer_id = rid;
    st->connect_time = Clock::now();
    st->connected.store(true);
    std::printf("[%s] CONNECTED to %s\n", st->role.c_str(), rid.c_str());
  } else if (status == MiniRtcConnectionDisconnected ||
             status == MiniRtcConnectionFailed ||
             status == MiniRtcConnectionClosed) {
    st->connected.store(false);
    std::printf("[%s] STATUS=%d (%s)\n", st->role.c_str(), (int)status, rid.c_str());
  }
}

void OnNetStatus(const char* peer_id, size_t peer_id_size, MiniRtcTraversalMode mode,
                 const MiniRtcNetTrafficStats* stats, const char*, size_t, void* ud) {
  auto* st = static_cast<PeerState*>(ud);
  std::lock_guard<std::mutex> lk(st->mtx);
  if (peer_id && peer_id_size > 0 && std::memchr(peer_id, '@', peer_id_size)) {
    st->assigned_identity.assign(peer_id, peer_id_size);
  }
  if (mode != MiniRtcTraversalUnknown) st->traversal_mode.store(mode);
  if (stats) st->last_stats = *stats;
}

void OnReceiveVideo(const MiniRtcVideoFrame* frame, const char*, size_t,
                    const char*, size_t, void* ud) {
  auto* st = static_cast<PeerState*>(ud);
  const int64_t now = NowMs();
  const int64_t prev = st->last_frame_ms.exchange(now);
  if (prev == 0) {
    st->first_frame_ms.store(now);
  } else {
    const int64_t gap = now - prev;
    int64_t cur_max = st->max_gap_ms.load();
    while (gap > cur_max && !st->max_gap_ms.compare_exchange_weak(cur_max, gap)) {}
  }
  st->last_w.store(frame->width);
  st->last_h.store(frame->height);
  if (frame->native_frame) {
    if (frame->native_frame->type == MiniRtcNativeVideoFrameCudaYuv444) {
      st->native_yuv444_frames.fetch_add(1);
    } else if (frame->native_frame->type == MiniRtcNativeVideoFrameCudaNv12 ||
               frame->native_frame->type == MiniRtcNativeVideoFrameD3D11Nv12) {
      st->native_nv12_frames.fetch_add(1);
    }
  }
  st->video_frames_received.fetch_add(1);
}

void OnReceiveData(const char*, size_t, const char*, size_t, const char*, size_t, void* ud) {
  auto* st = static_cast<PeerState*>(ud);
  st->data_received.fetch_add(1);
}

struct ScenarioOptions {
  std::string name;
  MiniRtcTurnMode turn_mode = MiniRtcTurnForceUdp;
  MiniRtcVideoCodec codec = MiniRtcVideoCodec::H265;
  MiniRtcVideoDegradationPreference pref = MiniRtcVideoDegradationPreference::Balanced;
  int width = 1280;
  int height = 720;
  int step1_w = 2496;
  int step1_h = 1404;
  int step2_w = 2560;
  int step2_h = 1440;
  int duration_sec = 12;
  int passes = 1;
  bool ultra_complex = false;
  bool test_pause_resume = false;
  bool test_color_444_toggle = false;
  bool native_output = false;
  bool periodic_fir = false;
  bool ctrl_hw_decode = true;
  // Sender ceiling while relayed; 0 keeps unbounded relay probing.
  int relay_max_bps = 0;
};

int EnvInt(const char* name, int fallback) {
  const char* v = std::getenv(name);
  return v && *v ? std::atoi(v) : fallback;
}

bool RunScenario(const ScenarioOptions& opt, const ServerProfile& srv) {
  std::printf("\n========================================================\n");
  std::printf("SCENARIO: %s (turn=%s codec=%d pref=%d %dx%d -> %dx%d -> %dx%d %ds x%d relay_max=%d)\n",
              opt.name.c_str(), MiniRtcTurnModeName(opt.turn_mode), (int)opt.codec,
              (int)opt.pref, opt.width, opt.height, opt.step1_w, opt.step1_h,
              opt.step2_w, opt.step2_h, opt.duration_sec, opt.passes,
              opt.relay_max_bps);
  std::printf("========================================================\n");
  std::fflush(stdout);

  PeerState host_st{"HOST"}, ctrl_st{"CTRL"};
  auto make_params = [&](PeerState& st, const char* uid) {
    MiniRtcParams p{};
    p.use_cfg_file = false;
    std::snprintf(p.signal_server_ip, sizeof(p.signal_server_ip), "%s", srv.signal_host.c_str());
    p.signal_server_port = srv.signal_port;
    std::snprintf(p.log_path, sizeof(p.log_path), ".");
    p.hardware_acceleration = true;
    p.native_video_output = opt.native_output;
    p.av1_encoding = (opt.codec == MiniRtcVideoCodec::AV1);
    p.turn_mode = opt.turn_mode;
    p.enable_srtp = true;
    p.video_content_type = MiniRtcVideoContentType::ScreenContent;
    p.video_quality = MiniRtcVideoQualityHigh;
    p.video_frame_rate = 60;
    p.video_degradation_preference = opt.pref;
    p.desktop_encoding_mode = MiniRtcDesktopEncodingMode::EncoderDefault;
    p.relay_max_bitrate_bps = opt.relay_max_bps;
    p.on_receive_video_frame = OnReceiveVideo;
    p.on_receive_data_buffer = OnReceiveData;
    p.on_signal_status = OnSignalStatus;
    p.on_connection_status = OnConnStatus;
    p.on_net_status_report = OnNetStatus;
    p.user_id = uid;
    p.user_data = &st;
    return p;
  };

  std::string host_uid = "";
  auto host_params = make_params(host_st, host_uid.c_str());
  MiniRtcPeerPtr* host = MiniRtcCreatePeerWithVideoCodec(&host_params, ".", opt.codec);
  MiniRtcAddVideoStream(host, "Display1");
  MiniRtcAddDataStream(host, "control_data", true);
  MiniRtcInit(host);

  // Wait for host signal login & assigned ID@password
  for (int i = 0; i < 100; ++i) {
    if (host_st.signal_ok.load()) {
      std::lock_guard<std::mutex> lk(host_st.mtx);
      if (host_st.assigned_identity.find('@') != std::string::npos) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  std::string target_id;
  {
    std::lock_guard<std::mutex> lk(host_st.mtx);
    target_id = host_st.assigned_identity;
  }
  if (target_id.find('@') == std::string::npos) {
    std::printf("FAIL: Host failed to login to signal server\n");
    MiniRtcDestroyPeer(&host);
    return false;
  }
  std::printf("[HOST] Assigned identity: %s\n", target_id.substr(0, target_id.find('@')).c_str());

  auto run_pass = [&](int pass_idx) -> bool {
    ctrl_st.signal_ok = false;
    ctrl_st.connected = false;
    ctrl_st.video_frames_received = 0;
    ctrl_st.native_nv12_frames = 0;
    ctrl_st.native_yuv444_frames = 0;
    ctrl_st.first_frame_ms = 0;
    ctrl_st.last_frame_ms = 0;
    ctrl_st.max_gap_ms = 0;
    ctrl_st.data_received = 0;
    host_st.connected = false;
    host_st.data_received = 0;

    std::string ctrl_uid = "C-" + target_id.substr(0, target_id.find('@'));
    auto ctrl_params = make_params(ctrl_st, ctrl_uid.c_str());
    ctrl_params.hardware_acceleration = opt.ctrl_hw_decode;
    MiniRtcPeerPtr* ctrl = MiniRtcCreatePeerWithVideoCodec(&ctrl_params, ".", opt.codec);
    MiniRtcAddDataStream(ctrl, "control_data", true);
    MiniRtcInit(ctrl);

    for (int i = 0; i < 100 && !ctrl_st.signal_ok.load(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));

    MiniRtcJoinConnection(ctrl, target_id.c_str());

    for (int i = 0; i < 150 && (!ctrl_st.connected.load() || !host_st.connected.load()); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));

    if (!ctrl_st.connected.load() || !host_st.connected.load()) {
      std::printf("FAIL [pass %d]: ICE connection failed (host=%d ctrl=%d)\n",
                  pass_idx, (int)host_st.connected.load(), (int)ctrl_st.connected.load());
      MiniRtcLeaveConnection(ctrl, target_id.c_str());
      MiniRtcDestroyPeer(&ctrl);
      return false;
    }

    std::string host_remote;
    {
      std::lock_guard<std::mutex> lk(host_st.mtx);
      host_remote = host_st.remote_peer_id;
    }

    // Stream synthetic desktop frames at 30 fps (33ms interval) while sending mouse/control packets
    std::vector<uint8_t> nv12;
    int cur_w = opt.width, cur_h = opt.height;
    int sent_frames = 0;
    const auto start = Clock::now();
    int last_sec_printed = -1;
    int prev_rx = 0;
    bool pause_tested = false;
    bool resume_tested = false;
    bool enabled_444 = false;
    bool disabled_444 = false;
    bool saw_444_encoder = false;
    bool saw_444_decoder = false;
    bool saw_420_after_revert = false;
    int nv12_at_revert = 0;
    int last_fir_sec = 0;
    // Per-second aggregates for the quality summary.
    int stat_seconds = 0, stat_fps_sum = 0, stat_rx_kbps_sum = 0;
    int stat_min_w = 1 << 30, stat_min_h = 1 << 30;
    float stat_max_loss = 0.0f, stat_loss_sum = 0.0f;
    bool stat_low_res = false;
    while (true) {
      const int elapsed_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
      const int elapsed_sec = elapsed_ms / 1000;
      if (elapsed_sec >= opt.duration_sec) break;

      // Simulate SyncGallery pause/resume race right after connect
      if (opt.test_pause_resume && !pause_tested && elapsed_ms >= 200) {
        pause_tested = true;
        int pr = MiniRtcSetVideoSendPaused(host, host_remote.data(), host_remote.size(), true);
        std::printf("[HOST] Simulated SyncGallery pause (fps=0) ret=%d\n", pr);
      }
      if (opt.test_pause_resume && pause_tested && !resume_tested && elapsed_ms >= 600) {
        resume_tested = true;
        int sr = MiniRtcUpdateVideoSettings(host, host_remote.data(), host_remote.size(),
                                            MiniRtcVideoQualityHigh, 60, opt.pref);
        int rr = MiniRtcUpdateVideoResolution(host, host_remote.data(), host_remote.size(), 0, 0);
        int ur = MiniRtcSetVideoSendPaused(host, host_remote.data(), host_remote.size(), false);
        std::printf("[HOST] Simulated SyncGallery resume (fps=60) settings=%d res=%d unpause=%d\n",
                    sr, rr, ur);
      }

      if (opt.step1_w > 0 && elapsed_sec >= opt.duration_sec / 3 &&
          elapsed_sec < (opt.duration_sec * 2) / 3 && cur_w != opt.step1_w) {
        cur_w = opt.step1_w;
        cur_h = opt.step1_h;
        std::printf("[HOST] Stepping source resolution -> %dx%d\n", cur_w, cur_h);
        std::fflush(stdout);
      } else if (opt.step2_w > 0 && elapsed_sec >= (opt.duration_sec * 2) / 3 &&
                 cur_w != opt.step2_w) {
        cur_w = opt.step2_w;
        cur_h = opt.step2_h;
        std::printf("[HOST] Stepping source resolution -> %dx%d\n", cur_w, cur_h);
        std::fflush(stdout);
      }

      if (opt.test_color_444_toggle && !enabled_444 && elapsed_sec >= 3) {
        enabled_444 = true;
        int rc444 = MiniRtcSetVideoColor444(
            host, host_remote.data(), host_remote.size(), true);
        std::printf("[HOST] Live toggle -> H.265 4:4:4 at t=%ds ret=%d\n",
                    elapsed_sec, rc444);
        std::fflush(stdout);
        if (rc444 != 0) {
          std::printf("FAIL: MiniRtcSetVideoColor444(true) returned %d\n", rc444);
          MiniRtcLeaveConnection(ctrl, target_id.c_str());
          MiniRtcDestroyPeer(&ctrl);
          return false;
        }
      }
      if (opt.test_color_444_toggle && enabled_444 && !disabled_444 &&
          elapsed_sec >= 8) {
        disabled_444 = true;
        nv12_at_revert = ctrl_st.native_nv12_frames.load();
        int rc420 = MiniRtcSetVideoColor444(
            host, host_remote.data(), host_remote.size(), false);
        std::printf("[HOST] Live toggle -> H.265 4:2:0 at t=%ds ret=%d (yuv444_rx=%d)\n",
                    elapsed_sec, rc420, ctrl_st.native_yuv444_frames.load());
        std::fflush(stdout);
        if (rc420 != 0) {
          std::printf("FAIL: MiniRtcSetVideoColor444(false) returned %d\n", rc420);
          MiniRtcLeaveConnection(ctrl, target_id.c_str());
          MiniRtcDestroyPeer(&ctrl);
          return false;
        }
      }

      if (opt.periodic_fir && elapsed_sec >= 3 && elapsed_sec - last_fir_sec >= 3) {
        last_fir_sec = elapsed_sec;
        int fir = MiniRtcRequestRemoteVideoKeyFrame(ctrl, "Display1");
        std::printf("[CTRL] Requested FIR at t=%ds ret=%d\n", elapsed_sec, fir);
      }

      FillDesktopNv12(nv12, cur_w, cur_h, sent_frames, opt.ultra_complex);
      MiniRtcVideoFrame vf{};
      vf.data = reinterpret_cast<const char*>(nv12.data());
      vf.size = static_cast<unsigned int>(nv12.size());
      vf.width = static_cast<unsigned int>(cur_w);
      vf.height = static_cast<unsigned int>(cur_h);
      vf.captured_timestamp = MiniRtcGetSystemTimeMicros(host);
      MiniRtcSendVideoFrameToPeer(host, &vf, "Display1", host_remote.data(), host_remote.size());
      sent_frames++;

      // Send a mouse/control data message from controller -> host every 5 frames
      if (sent_frames % 5 == 0) {
        const char* mouse_msg = "{\"type\":1,\"x\":0.5,\"y\":0.5}";
        MiniRtcSendReliableDataFrame(ctrl, mouse_msg, std::strlen(mouse_msg), "control_data");
      }

      if (elapsed_sec != last_sec_printed) {
        last_sec_printed = elapsed_sec;
        int rx = ctrl_st.video_frames_received.load();
        int delta_rx = rx - prev_rx;
        prev_rx = rx;
        MiniRtcNetTrafficStats hs{}, cs{};
        { std::lock_guard<std::mutex> lk(host_st.mtx); hs = host_st.last_stats; }
        { std::lock_guard<std::mutex> lk(ctrl_st.mtx); cs = ctrl_st.last_stats; }
        if (std::strstr(hs.video_encoder, "4:4:4") != nullptr) saw_444_encoder = true;
        if (std::strstr(cs.video_decoder, "4:4:4") != nullptr) saw_444_decoder = true;
        if (disabled_444 && elapsed_sec >= 10 &&
            std::strstr(hs.video_encoder, "4:4:4") == nullptr &&
            std::strstr(cs.video_decoder, "4:4:4") == nullptr &&
            std::strstr(hs.video_encoder, "H.265") != nullptr &&
            std::strstr(cs.video_decoder, "H.265") != nullptr) {
          saw_420_after_revert = true;
        }
        std::printf("[pass %d t=%2ds] mode=%d sent=%d rx=%d (+%d fps) size=%dx%d max_gap=%lldms "
                    "enc='%s' dec='%s' tx_v=%ukbps rx_v=%ukbps tx_pkt=%u rx_pkt=%u loss=%.2f rtt=%.1fms ctrl_data_rx=%d\n",
                    pass_idx, elapsed_sec, ctrl_st.traversal_mode.load(), sent_frames, rx, delta_rx,
                    ctrl_st.last_w.load(), ctrl_st.last_h.load(),
                    (long long)ctrl_st.max_gap_ms.load(),
                    hs.video_encoder, cs.video_decoder,
                    hs.video_outbound_stats.bitrate / 1000u, cs.video_inbound_stats.bitrate / 1000u,
                    hs.video_outbound_stats.rtp_packet_count, cs.video_inbound_stats.rtp_packet_count,
                    cs.video_inbound_stats.loss_rate, cs.rtt_ms,
                    host_st.data_received.load());
        std::fflush(stdout);
        // Skip the first partial second: it starts before the first keyframe.
        if (elapsed_sec >= 1 && delta_rx > 0) {
          ++stat_seconds;
          stat_fps_sum += delta_rx;
          stat_rx_kbps_sum += static_cast<int>(cs.video_inbound_stats.bitrate / 1000u);
          stat_loss_sum += cs.video_inbound_stats.loss_rate;
          if (cs.video_inbound_stats.loss_rate > stat_max_loss)
            stat_max_loss = cs.video_inbound_stats.loss_rate;
          if (ctrl_st.last_w.load() > 0) {
            stat_min_w = std::min(stat_min_w, ctrl_st.last_w.load());
            stat_min_h = std::min(stat_min_h, ctrl_st.last_h.load());
            if (ctrl_st.last_w.load() < opt.width / 2) stat_low_res = true;
          }
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }

    const int final_rx = ctrl_st.video_frames_received.load();
    const int final_nv12 = ctrl_st.native_nv12_frames.load();
    const int final_yuv444 = ctrl_st.native_yuv444_frames.load();
    const int64_t tail_stall_ms =
        ctrl_st.last_frame_ms.load() > 0 ? (NowMs() - ctrl_st.last_frame_ms.load()) : -1;
    std::printf("[pass %d SUMMARY] sent=%d decoded=%d max_gap=%lldms tail_stall=%lldms data_rx=%d native_nv12=%d native_yuv444=%d\n",
                pass_idx, sent_frames, final_rx, (long long)ctrl_st.max_gap_ms.load(),
                (long long)tail_stall_ms, host_st.data_received.load(),
                final_nv12, final_yuv444);
    std::printf("[pass %d QUALITY] steady_seconds=%d avg_fps=%.1f avg_rx_kbps=%d "
                "max_loss=%.2f avg_loss=%.3f min_size=%dx%d dropped_below_half_source=%d\n",
                pass_idx, stat_seconds,
                stat_seconds ? static_cast<double>(stat_fps_sum) / stat_seconds : 0.0,
                stat_seconds ? stat_rx_kbps_sum / stat_seconds : 0,
                stat_max_loss, stat_seconds ? stat_loss_sum / stat_seconds : 0.0f,
                stat_seconds ? stat_min_w : 0, stat_seconds ? stat_min_h : 0,
                stat_low_res ? 1 : 0);
    std::fflush(stdout);

    MiniRtcLeaveConnection(ctrl, target_id.c_str());
    MiniRtcDestroyPeer(&ctrl);
    bool pass_ok = final_rx >= 10 && tail_stall_ms >= 0 && tail_stall_ms < 2500;
    if (opt.test_color_444_toggle) {
      const bool toggle_ok = final_yuv444 >= 10 &&
                             final_nv12 > nv12_at_revert + 10 &&
                             saw_444_encoder && saw_444_decoder &&
                             saw_420_after_revert;
      std::printf("[pass %d 444_TOGGLE] ok=%d yuv444_frames=%d nv12_after_revert=%d "
                  "saw_444_enc=%d saw_444_dec=%d saw_420_after_revert=%d\n",
                  pass_idx, toggle_ok ? 1 : 0, final_yuv444,
                  final_nv12 - nv12_at_revert, saw_444_encoder ? 1 : 0,
                  saw_444_decoder ? 1 : 0, saw_420_after_revert ? 1 : 0);
      std::fflush(stdout);
      pass_ok = pass_ok && toggle_ok;
    }
    return pass_ok;
  };

  bool ok = true;
  for (int p = 1; p <= opt.passes; ++p) {
    if (p > 1) std::this_thread::sleep_for(std::chrono::milliseconds(400));
    ok = run_pass(p) && ok;
  }

  MiniRtcDestroyPeer(&host);
  return ok;
}

}  // namespace

int main(int argc, char** argv) {
  std::string sidecar =
      argc > 1 ? argv[1]
               : "c:\\Users\\admin\\PycharmProjects\\hagedesk\\hagedesk\\release\\HageDesk-win-x64-v1.0.5\\hagedesk.server.json";
  ServerProfile srv;
  if (!LoadServerProfile(sidecar, srv)) {
    std::fprintf(stderr, "Failed to load %s\n", sidecar.c_str());
    return 2;
  }
  MiniRtcConfigureLogging(MiniRtcLogInfo, OnLog, nullptr);
  MiniRtcSetCustomTlsTrust(srv.ca_pem.c_str(), srv.spki_pin.c_str());

  // Optional overrides so the same binary can A/B a setting or shorten a run:
  //   HD_E2E_ONLY=substr1,substr2   run scenarios whose name contains a filter
  //   HD_E2E_RELAY_MAX=1400000      relay sender ceiling in bps
  //   HD_E2E_DURATION=12            seconds per pass (0 keeps the scenario default)
  //   HD_E2E_PASSES=1               passes (0 keeps the scenario default)
  //   HD_E2E_LOGALL=1               print every INFO log line, not only keywords
  std::vector<ScenarioOptions> scenarios;
  {
    ScenarioOptions opt;
    opt.name = "TURN_H265_2496x1404_HighEntropy_PauseResume_FIR_3xReconnect";
    opt.turn_mode = MiniRtcTurnForceUdp;
    opt.codec = MiniRtcVideoCodec::H265;
    opt.pref = MiniRtcVideoDegradationPreference::Balanced;
    opt.width = 1280; opt.height = 720;
    opt.step1_w = 2496; opt.step1_h = 1404;
    opt.step2_w = 2560; opt.step2_h = 1440;
    opt.duration_sec = 12;
    opt.passes = 3;
    opt.ultra_complex = true;
    opt.test_pause_resume = true;
    opt.periodic_fir = true;
    scenarios.push_back(opt);
  }
  {
    ScenarioOptions opt;
    opt.name = "TURN_H265_Balanced_720p_UltraComplex";
    opt.turn_mode = MiniRtcTurnForceUdp;
    opt.codec = MiniRtcVideoCodec::H265;
    opt.pref = MiniRtcVideoDegradationPreference::Balanced;
    opt.width = 1280; opt.height = 720;
    opt.step1_w = 2496; opt.step1_h = 1404;
    opt.step2_w = 2560; opt.step2_h = 1440;
    opt.duration_sec = 30;
    opt.ultra_complex = true;
    scenarios.push_back(opt);
  }
  {
    ScenarioOptions opt;
    opt.name = "TURN_H265_MaintainResolution_1440p_UltraComplex";
    opt.turn_mode = MiniRtcTurnForceUdp;
    opt.codec = MiniRtcVideoCodec::H265;
    opt.pref = MiniRtcVideoDegradationPreference::MaintainResolution;
    opt.width = 2560; opt.height = 1440;
    opt.step1_w = 2496; opt.step1_h = 1404;
    opt.step2_w = 2560; opt.step2_h = 1440;
    opt.duration_sec = 10;
    opt.passes = 1;
    opt.ultra_complex = true;
    opt.periodic_fir = true;
    scenarios.push_back(opt);
  }
  {
    ScenarioOptions opt;
    opt.name = "P2P_H265_720p_to_2496x1404_to_1440p";
    opt.turn_mode = MiniRtcTurnAutoUdpTcp;
    opt.codec = MiniRtcVideoCodec::H265;
    opt.pref = MiniRtcVideoDegradationPreference::Balanced;
    opt.width = 1280; opt.height = 720;
    opt.step1_w = 2496; opt.step1_h = 1404;
    opt.step2_w = 2560; opt.step2_h = 1440;
    opt.duration_sec = 10;
    opt.passes = 1;
    opt.ultra_complex = true;
    scenarios.push_back(opt);
  }
  {
    ScenarioOptions opt;
    opt.name = "TURN_H264_720p_to_1440p_UltraComplex";
    opt.turn_mode = MiniRtcTurnForceUdp;
    opt.codec = MiniRtcVideoCodec::H264;
    opt.pref = MiniRtcVideoDegradationPreference::Balanced;
    opt.width = 1280; opt.height = 720;
    opt.step1_w = 2496; opt.step1_h = 1404;
    opt.step2_w = 2560; opt.step2_h = 1440;
    opt.duration_sec = 10;
    opt.passes = 1;
    opt.ultra_complex = true;
    opt.periodic_fir = true;
    scenarios.push_back(opt);
  }
  {
    ScenarioOptions opt;
    opt.name = "P2P_H264_MaintainResolution_1440p_HighProfile";
    opt.turn_mode = MiniRtcTurnAutoUdpTcp;
    opt.codec = MiniRtcVideoCodec::H264;
    opt.pref = MiniRtcVideoDegradationPreference::MaintainResolution;
    opt.width = 2560; opt.height = 1440;
    opt.step1_w = 2560; opt.step1_h = 1440;
    opt.step2_w = 2560; opt.step2_h = 1440;
    opt.duration_sec = 10;
    opt.passes = 1;
    opt.ultra_complex = true;
    scenarios.push_back(opt);
  }
  {
    ScenarioOptions opt;
    opt.name = "P2P_H264_OpenH264SoftwareDecode_1440p";
    opt.turn_mode = MiniRtcTurnAutoUdpTcp;
    opt.codec = MiniRtcVideoCodec::H264;
    opt.pref = MiniRtcVideoDegradationPreference::MaintainResolution;
    opt.width = 2560; opt.height = 1440;
    opt.step1_w = 2560; opt.step1_h = 1440;
    opt.step2_w = 2560; opt.step2_h = 1440;
    opt.duration_sec = 8;
    opt.passes = 1;
    opt.ultra_complex = true;
    opt.ctrl_hw_decode = false;
    scenarios.push_back(opt);
  }
  if (MiniRtcSupportsHevc444Encode() && MiniRtcSupportsHevc444Decode()) {
    ScenarioOptions opt;
    opt.name = "P2P_H265_444_Toggle_1440p";
    opt.turn_mode = MiniRtcTurnAutoUdpTcp;
    opt.codec = MiniRtcVideoCodec::H265;
    opt.pref = MiniRtcVideoDegradationPreference::MaintainResolution;
    opt.width = 2560; opt.height = 1440;
    opt.step1_w = 2560; opt.step1_h = 1440;
    opt.step2_w = 2560; opt.step2_h = 1440;
    opt.duration_sec = 13;
    opt.passes = 1;
    opt.ultra_complex = true;
    opt.native_output = true;
    opt.test_color_444_toggle = true;
    scenarios.push_back(opt);
  }

  const int relay_max = EnvInt("HD_E2E_RELAY_MAX", 0);
  const int duration = EnvInt("HD_E2E_DURATION", 0);
  const int passes = EnvInt("HD_E2E_PASSES", 0);
  std::string only = std::getenv("HD_E2E_ONLY") ? std::getenv("HD_E2E_ONLY") : "";
  std::vector<std::string> filters;
  size_t pos = 0;
  while (!only.empty()) {
    const size_t comma = only.find(',', pos);
    filters.push_back(only.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
    if (comma == std::string::npos) break;
    pos = comma + 1;
  }

  bool all_ok = true;
  int ran = 0;
  for (auto& opt : scenarios) {
    bool selected = filters.empty();
    for (const auto& f : filters) if (!f.empty() && opt.name.find(f) != std::string::npos) selected = true;
    if (!selected) continue;
    opt.relay_max_bps = relay_max;
    if (duration > 0) opt.duration_sec = duration;
    if (passes > 0) opt.passes = passes;
    all_ok &= RunScenario(opt, srv);
    ++ran;
  }
  if (!ran) std::fprintf(stderr, "No scenario matched HD_E2E_ONLY='%s'\n", only.c_str());

  const bool fake_ip_clean = !g_saw_198_18_candidate.load();
  const bool no_budget_loop = g_max_budget_retry_attempt.load() < 5;
  all_ok = all_ok && fake_ip_clean && no_budget_loop && ran > 0;
  std::printf("\nSAW_FAKE_IP_198_18=%d\n", g_saw_198_18_candidate.load() ? 1 : 0);
  std::printf("MAX_KEYFRAME_BUDGET_RETRY_ATTEMPT=%d\n", g_max_budget_retry_attempt.load());
  std::printf("ALL_E2E_SCENARIOS_OK=%d\n", all_ok ? 1 : 0);
  return all_ok ? 0 : 1;
}
