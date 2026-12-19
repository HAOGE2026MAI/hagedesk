// HageDesk Comprehensive 8-Dimension Local & Edge-Case Audit Suite
//
// Covers every remaining local verification & stress gap:
//   1. capture     : Real Windows DXGI + WGC (wgc_plugin.dll) + GDI capture,
//                    empirical 8-frame x 45ms progressive settle tail -> 1fps idle,
//                    and D3D11Nv12/D3D11Bgra zero-copy counters (cap_cpu == 0).
//   2. resolutions : 4K (3840x2160) 4:2:0 & 4:4:4 + non-16-aligned (1366x768,
//                    2496x1404, 640x358) via real DirectPeer (LAN IP Direct,
//                    zero signal server!) + Lanczos-2 downscale + 8-color patches.
//   3. codecs      : NVENC H.265 (4:2:0 & 4:4:4), NVENC H.264 (maxQP/zero tint),
//                    and OpenH264 software fallback (hardware_acceleration=false).
//   4. stress      : Continuous 60fps high-motion (600 frames) + 10x scroll-start
//                    -> abrupt-stop settle cycles (latency, RSS memory, convergence).
//   5. file        : Production crossdesk::file_transfer::Session real disk tests:
//                    0-byte file, UTF-8 Chinese filename, mid-transfer CancelSend
//                    + staging cleanup + recovery, 3-file batch, path-traversal guard.
//   6. mic         : Reverse Microphone (kMicrophoneStream) Controller -> Host PCM.
//   7. perm        : SessionPermissionsGuard View-Only enforcement & monotonicity.
//   8. terminal    : Real Windows ConPTY TerminalService (open, input, output,
//                    resize, 8KB reconnect replay ring buffer, peer isolation).
//   9. portfwd     : Real TCP PortForwardMux 256KB echo over 64KB flow-control
//                    window + reverse-SSRF protection (allow_inbound_open=false).
//  10. misc        : ClipboardImage PNG encode/decode & >8MiB guard, ConfigCenter
//                    full settings persistence round-trip, LanAuthLimiter lockout.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <roapi.h>
#include <psapi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <GL/gl.h>
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
using PFNGLGENFRAMEBUFFERSPROC = void(APIENTRY*)(GLsizei, GLuint*);
using PFNGLDELETEFRAMEBUFFERSPROC = void(APIENTRY*)(GLsizei, const GLuint*);
using PFNGLBINDFRAMEBUFFERPROC = void(APIENTRY*)(GLenum, GLuint);
using PFNGLFRAMEBUFFERTEXTURE2DPROC = void(APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
using PFNGLCHECKFRAMEBUFFERSTATUSPROC = GLenum(APIENTRY*)(GLenum);

#include <minirtc.h>
#include <file_transfer_core.h>
#include <file_transfer_format.h>
#include <stream_names.h>
#include <libyuv.h>
#include <nlohmann/json.hpp>

#include "config_center/config_center.h"
#include "hagedesk/clipboard_image.h"
#include "hagedesk/permissions_guard.h"
#include "hagedesk/port_forward_mux.h"
#include "hagedesk/terminal_service.h"
#include "network/lan/lan_auth_limiter.h"
#include "platform/common/gui/opengl_video_renderer.h"
#include "platform/windows/screen_capturer/dxgi_nv12_frames.h"
#include "platform/windows/screen_capturer/screen_capturer_dxgi.h"
#include "platform/windows/screen_capturer/screen_capturer_gdi.h"
#include "platform/windows/screen_capturer/wgc_plugin_capturer.h"
#include "rd_log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace crossdesk {
bool SupportsServiceAutostart() { return false; }
bool IsServiceAutostartEnabled() { return false; }
bool ServiceAutostartMatches(bool) { return false; }
bool SetServiceAutostart(bool, std::string&,
                         const std::function<bool(std::string&)>&) {
  return false;
}
}  // namespace crossdesk

namespace {

using Clock = std::chrono::steady_clock;

int64_t NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             Clock::now().time_since_epoch())
      .count();
}
int64_t NowMs() { return NowUs() / 1000; }

double ProcessWorkingSetMb() {
  PROCESS_MEMORY_COUNTERS pmc{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
    return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
  }
  return 0.0;
}

uint64_t Fnv1a64(const uint8_t* data, size_t len) {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < len; ++i) {
    h ^= data[i];
    h *= 1099511628211ULL;
  }
  return h;
}

double Percentile(std::vector<double> v, double p) {
  if (v.empty()) return 0.0;
  std::sort(v.begin(), v.end());
  size_t idx = static_cast<size_t>(std::clamp(p, 0.0, 1.0) * (v.size() - 1));
  return v[idx];
}

// ---- Offscreen WGL OpenGL 3.3+ Context + FBO ----
class OffscreenGlContext {
 public:
  bool Init() {
    WNDCLASSW wc{};
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HageDeskAuditGlClass";
    RegisterClassW(&wc);
    hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"HageAuditGL",
                            WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                            wc.hInstance, nullptr);
    if (!hwnd_) return false;
    hdc_ = GetDC(hwnd_);
    if (!hdc_) return false;
    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cAlphaBits = 8;
    const int pf = ChoosePixelFormat(hdc_, &pfd);
    if (!pf || !SetPixelFormat(hdc_, pf, &pfd)) return false;
    hglrc_ = wglCreateContext(hdc_);
    if (!hglrc_ || !wglMakeCurrent(hdc_, hglrc_)) return false;
    glGenFramebuffers_ = reinterpret_cast<PFNGLGENFRAMEBUFFERSPROC>(
        wglGetProcAddress("glGenFramebuffers"));
    glDeleteFramebuffers_ = reinterpret_cast<PFNGLDELETEFRAMEBUFFERSPROC>(
        wglGetProcAddress("glDeleteFramebuffers"));
    glBindFramebuffer_ = reinterpret_cast<PFNGLBINDFRAMEBUFFERPROC>(
        wglGetProcAddress("glBindFramebuffer"));
    glFramebufferTexture2D_ = reinterpret_cast<PFNGLFRAMEBUFFERTEXTURE2DPROC>(
        wglGetProcAddress("glFramebufferTexture2D"));
    glCheckFramebufferStatus_ = reinterpret_cast<PFNGLCHECKFRAMEBUFFERSTATUSPROC>(
        wglGetProcAddress("glCheckFramebufferStatus"));
    return glGenFramebuffers_ && glDeleteFramebuffers_ && glBindFramebuffer_ &&
           glFramebufferTexture2D_ && glCheckFramebufferStatus_;
  }
  bool BeginFbo(int w, int h) {
    if (fbo_w_ != w || fbo_h_ != h) {
      DestroyFbo();
      glGenFramebuffers_(1, &fbo_);
      glGenTextures(1, &fbo_tex_);
      glBindTexture(GL_TEXTURE_2D, fbo_tex_);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, nullptr);
      glBindFramebuffer_(GL_FRAMEBUFFER, fbo_);
      glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_TEXTURE_2D, fbo_tex_, 0);
      if (glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        DestroyFbo();
        return false;
      }
      fbo_w_ = w;
      fbo_h_ = h;
    } else {
      glBindFramebuffer_(GL_FRAMEBUFFER, fbo_);
    }
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    return true;
  }
  void ReadRgb(int w, int h, std::vector<uint8_t>& out_rgb) {
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    out_rgb.resize(static_cast<size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y) {
      const uint8_t* src = rgba.data() + static_cast<size_t>(h - 1 - y) * w * 4;
      uint8_t* dst = out_rgb.data() + static_cast<size_t>(y) * w * 3;
      for (int x = 0; x < w; ++x) {
        dst[x * 3 + 0] = src[x * 4 + 0];
        dst[x * 3 + 1] = src[x * 4 + 1];
        dst[x * 3 + 2] = src[x * 4 + 2];
      }
    }
    glBindFramebuffer_(GL_FRAMEBUFFER, 0);
  }
  void DestroyFbo() {
    if (fbo_) { glDeleteFramebuffers_(1, &fbo_); fbo_ = 0; }
    if (fbo_tex_) { glDeleteTextures(1, &fbo_tex_); fbo_tex_ = 0; }
    fbo_w_ = fbo_h_ = 0;
  }
  ~OffscreenGlContext() {
    DestroyFbo();
    if (hglrc_) { wglMakeCurrent(nullptr, nullptr); wglDeleteContext(hglrc_); }
    if (hdc_ && hwnd_) ReleaseDC(hwnd_, hdc_);
    if (hwnd_) DestroyWindow(hwnd_);
  }

 private:
  HWND hwnd_ = nullptr;
  HDC hdc_ = nullptr;
  HGLRC hglrc_ = nullptr;
  GLuint fbo_ = 0, fbo_tex_ = 0;
  int fbo_w_ = 0, fbo_h_ = 0;
  PFNGLGENFRAMEBUFFERSPROC glGenFramebuffers_ = nullptr;
  PFNGLDELETEFRAMEBUFFERSPROC glDeleteFramebuffers_ = nullptr;
  PFNGLBINDFRAMEBUFFERPROC glBindFramebuffer_ = nullptr;
  PFNGLFRAMEBUFFERTEXTURE2DPROC glFramebufferTexture2D_ = nullptr;
  PFNGLCHECKFRAMEBUFFERSTATUSPROC glCheckFramebufferStatus_ = nullptr;
};

// ---- Crisp Synthetic Desktop Chart (supports ANY resolution + vertical scroll!) ----
void RenderSyntheticDesktopBgra(std::vector<uint8_t>& bgra,
                                std::vector<uint8_t>& rgb_gt,
                                int W, int H, int scroll_px) {
  bgra.assign(static_cast<size_t>(W) * H * 4, 255);
  rgb_gt.resize(static_cast<size_t>(W) * H * 3);

  auto set_px = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b) {
    if (x < 0 || x >= W || y < 0 || y >= H) return;
    size_t i = (static_cast<size_t>(y) * W + x) * 4;
    bgra[i + 0] = b; bgra[i + 1] = g; bgra[i + 2] = r; bgra[i + 3] = 255;
  };
  auto fill_rect = [&](int x0, int y0, int rw, int rh, uint8_t r, uint8_t g, uint8_t b) {
    for (int y = std::max(0, y0); y < std::min(H, y0 + rh); ++y)
      for (int x = std::max(0, x0); x < std::min(W, x0 + rw); ++x)
        set_px(x, y, r, g, b);
  };

  // Left half: Dark IDE (#1c1f2c); Right half: Pure white document (#ffffff)
  fill_rect(0, 0, W / 2, H, 28, 31, 44);
  fill_rect(W / 2, 0, W - W / 2, H, 255, 255, 255);
  // Top header bar
  fill_rect(0, 0, W, std::min(28, H / 12), 241, 245, 249);

  // Sharp scrolling code-like horizontal & vertical strokes (1px & 2px features)
  const int top_y = std::min(36, H / 10);
  const int bot_y = H - std::max(44, H / 8);
  for (int row = 0; row < 120; ++row) {
    const int y = top_y + ((row * 16 + scroll_px) % std::max(16, bot_y - top_y));
    if (y + 9 >= bot_y) continue;
    // Left dark panel colorful 1px/2px glyphs
    const uint8_t colors[6][3] = {
        {255, 85, 85}, {80, 250, 123}, {139, 233, 253},
        {255, 184, 108}, {255, 121, 198}, {248, 248, 242}};
    const auto& c = colors[row % 6];
    for (int col = 12; col + 6 < W / 2 - 12; col += 8) {
      const uint32_t mask = static_cast<uint32_t>((row * 73 + col * 19 + 13) & 0xFF);
      for (int gy = 0; gy < 7; ++gy) {
        for (int gx = 0; gx < 5; ++gx) {
          if (((mask >> ((gx + gy) & 7)) & 1) && (gx == 0 || gx == 4 || gy == 0 || gy == 3 || gy == 6)) {
            set_px(col + gx, y + gy, c[0], c[1], c[2]);
          }
        }
      }
    }
    // Right white panel crisp dark text strokes
    const uint8_t lcolors[4][3] = {
        {17, 24, 39}, {190, 24, 39}, {29, 78, 216}, {21, 128, 61}};
    const auto& lc = lcolors[row % 4];
    for (int col = W / 2 + 12; col + 6 < W - 12; col += 8) {
      const uint32_t mask = static_cast<uint32_t>((row * 41 + col * 29 + 7) & 0xFF);
      for (int gy = 0; gy < 7; ++gy) {
        for (int gx = 0; gx < 5; ++gx) {
          if (((mask >> ((gx + gy) & 7)) & 1) && (gx == 0 || gx == 4 || gy == 0 || gy == 3 || gy == 6)) {
            set_px(col + gx, y + gy, lc[0], lc[1], lc[2]);
          }
        }
      }
    }
  }

  // Exact 1px border markers on far-right & bottom edges to catch non-16-aligned stride bugs!
  fill_rect(W - 2, 0, 2, H, 0, 200, 255);
  fill_rect(0, H - 2, W, 2, 255, 160, 0);

  // 8-color reference patches in bottom-left
  const uint8_t patches[8][3] = {
      {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {0, 255, 255},
      {255, 255, 0}, {255, 0, 255}, {255, 255, 255}, {28, 31, 44}};
  const int pw = std::max(16, std::min(48, W / 24));
  const int ph = std::max(16, std::min(32, H / 20));
  const int py = H - ph - 8;
  for (int i = 0; i < 8; ++i) {
    fill_rect(12 + i * (pw + 4), py, pw, ph, patches[i][0], patches[i][1], patches[i][2]);
  }

  for (size_t p = 0; p < static_cast<size_t>(W) * H; ++p) {
    rgb_gt[p * 3 + 0] = bgra[p * 4 + 2];
    rgb_gt[p * 3 + 1] = bgra[p * 4 + 1];
    rgb_gt[p * 3 + 2] = bgra[p * 4 + 0];
  }
}

struct ImageMetrics {
  double psnr_rgb = 0.0;
  double psnr_y = 0.0;
  int patch_max_err = 0;
  int white_err = 0;
};

ImageMetrics CompareRgb(const std::vector<uint8_t>& ref,
                        const std::vector<uint8_t>& dec, int W, int H) {
  ImageMetrics m{};
  if (ref.size() != dec.size() || ref.size() != static_cast<size_t>(W) * H * 3) return m;
  double mse_rgb = 0.0, mse_y = 0.0;
  const size_t n = static_cast<size_t>(W) * H;
  for (size_t i = 0; i < n; ++i) {
    const double r0 = ref[i * 3 + 0], g0 = ref[i * 3 + 1], b0 = ref[i * 3 + 2];
    const double r1 = dec[i * 3 + 0], g1 = dec[i * 3 + 1], b1 = dec[i * 3 + 2];
    mse_rgb += ((r0 - r1) * (r0 - r1) + (g0 - g1) * (g0 - g1) + (b0 - b1) * (b0 - b1)) / 3.0;
    const double y0 = 0.299 * r0 + 0.587 * g0 + 0.114 * b0;
    const double y1 = 0.299 * r1 + 0.587 * g1 + 0.114 * b1;
    mse_y += (y0 - y1) * (y0 - y1);
  }
  mse_rgb /= static_cast<double>(n);
  mse_y /= static_cast<double>(n);
  m.psnr_rgb = mse_rgb < 1e-9 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse_rgb);
  m.psnr_y = mse_y < 1e-9 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse_y);

  // Measure 8 color patches (interior mean)
  const uint8_t patches[8][3] = {
      {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {0, 255, 255},
      {255, 255, 0}, {255, 0, 255}, {255, 255, 255}, {28, 31, 44}};
  const int pw = std::max(16, std::min(48, W / 24));
  const int ph = std::max(16, std::min(32, H / 20));
  const int py = H - ph - 8;
  for (int i = 0; i < 8; ++i) {
    const int x0 = 12 + i * (pw + 4) + pw / 4;
    const int y0 = py + ph / 4;
    const int x1 = 12 + i * (pw + 4) + (pw * 3) / 4;
    const int y1 = py + (ph * 3) / 4;
    double sr = 0, sg = 0, sb = 0;
    int cnt = 0;
    for (int y = y0; y < y1; ++y) {
      for (int x = x0; x < x1; ++x) {
        size_t idx = (static_cast<size_t>(y) * W + x) * 3;
        sr += dec[idx + 0]; sg += dec[idx + 1]; sb += dec[idx + 2];
        ++cnt;
      }
    }
    if (cnt > 0) {
      int dr = std::abs(static_cast<int>(std::lround(sr / cnt)) - patches[i][0]);
      int dg = std::abs(static_cast<int>(std::lround(sg / cnt)) - patches[i][1]);
      int db = std::abs(static_cast<int>(std::lround(sb / cnt)) - patches[i][2]);
      int e = std::max({dr, dg, db});
      m.patch_max_err = std::max(m.patch_max_err, e);
      if (i == 6) m.white_err = e;
    }
  }
  return m;
}

// ---- Reusable Zero-Signal-Server DirectPeer Pair (LAN IP Direct!) ----
struct DirectEndpoint {
  MiniRtcPeerPtr* peer = nullptr;
  MiniRtcPeerPtr* other = nullptr;
  std::atomic<bool> connected{false};
  std::atomic<int> video_frames{0};
  std::atomic<int> native_nv12{0};
  std::atomic<int> native_yuv444{0};
  std::atomic<int> cpu_frames{0};
  std::atomic<int> last_w{0};
  std::atomic<int> last_h{0};
  std::atomic<int> audio_frames{0};
  std::atomic<double> audio_rms_sum{0.0};
  std::atomic<int> direct_errors{0};
  crossdesk::OpenGlVideoRenderer* renderer = nullptr;
  std::mutex mtx;
  std::vector<double> frame_latencies_ms;
  std::vector<uint8_t> last_cpu_nv12;
  int last_cpu_w = 0, last_cpu_h = 0;
};

struct DirectSignalBridge {
  DirectEndpoint* target = nullptr;
  std::mutex q_mtx;
  std::condition_variable q_cv;
  std::vector<std::string> queue;
  std::atomic<bool> stop{false};
  std::thread worker;

  void Start(DirectEndpoint* dst) {
    target = dst;
    stop.store(false);
    worker = std::thread([this]() {
      for (;;) {
        std::vector<std::string> batch;
        {
          std::unique_lock lk(q_mtx);
          q_cv.wait(lk, [&] { return stop.load() || !queue.empty(); });
          if (stop.load() && queue.empty()) break;
          batch.swap(queue);
        }
        for (const auto& msg : batch) {
          if (stop.load()) break;
          if (target && target->peer) {
            auto j = nlohmann::json::parse(msg, nullptr, false);
            if (!j.is_object() || !j.contains("type")) continue;
            const std::string type = j.value("type", "");
            nlohmann::json out;
            if (type == "offer" || type == "answer") {
              out = {{"type", type},
                     {"sdp", j.at("sdp")},
                     {"session_id", j.at("transmission_id")}};
            } else if (type == "new_candidate") {
              out = {{"type", "candidate"},
                     {"ufrag", j.at("ufrag")},
                     {"session_id", j.at("transmission_id")}};
              if (j.at("sdp") == "a=end-of-candidates\r\n") {
                out["end_of_candidates"] = true;
              } else {
                out["candidate"] = j.at("sdp");
              }
            } else {
              continue;
            }
            const std::string wire = out.dump();
            MiniRtcReceiveDirectSignal(target->peer, wire.data(), wire.size());
          }
        }
      }
    });
  }

  void Enqueue(const char* msg, size_t size) {
    {
      std::lock_guard lk(q_mtx);
      queue.emplace_back(msg, size);
    }
    q_cv.notify_one();
  }

  void Stop() {
    stop.store(true);
    q_cv.notify_all();
    if (worker.joinable()) worker.join();
  }
  ~DirectSignalBridge() { Stop(); }
};

int OnDirectSendSignal(const char* msg, size_t size, void* ctx) {
  auto* b = static_cast<DirectSignalBridge*>(ctx);
  if (!b || !b->target || !b->target->peer) return -1;
  b->Enqueue(msg, size);
  return 0;
}

void OnDirectError(MiniRtcDirectError err, void* ctx) {
  auto* b = static_cast<DirectSignalBridge*>(ctx);
  if (b && b->target) b->target->direct_errors.fetch_add(1);
  std::fprintf(stderr, "[DIRECT ERR] code=%d\n", static_cast<int>(err));
}

void OnDirectConnStatus(MiniRtcConnectionStatus st, const char*, size_t,
                        void* ud) {
  auto* ep = static_cast<DirectEndpoint*>(ud);
  if (st == MiniRtcConnectionConnected) ep->connected.store(true);
  else if (st == MiniRtcConnectionDisconnected ||
           st == MiniRtcConnectionFailed || st == MiniRtcConnectionClosed) ep->connected.store(false);
}

void OnDirectVideo(const MiniRtcVideoFrame* f, const char*, size_t,
                   const char*, size_t, void* ud) {
  auto* ep = static_cast<DirectEndpoint*>(ud);
  if (!f) return;
  const int64_t now = MiniRtcGetSystemTimeMicros(ep->peer);
  if (f->captured_timestamp > 0 && now >= f->captured_timestamp) {
    double lat = static_cast<double>(now - f->captured_timestamp) / 1000.0;
    if (lat >= 0.0 && lat < 5000.0) {
      std::lock_guard lk(ep->mtx);
      ep->frame_latencies_ms.push_back(lat);
    }
  }
  ep->last_w.store(static_cast<int>(f->width));
  ep->last_h.store(static_cast<int>(f->height));
  if (f->native_frame) {
    if (f->native_frame->type == MiniRtcNativeVideoFrameCudaYuv444)
      ep->native_yuv444.fetch_add(1);
    else
      ep->native_nv12.fetch_add(1);
    if (ep->renderer && ep->renderer->IsReady()) {
      ep->renderer->SubmitNativeFrame("audit", *f->native_frame);
    }
  } else if (f->data && f->size > 0) {
    ep->cpu_frames.fetch_add(1);
    if (ep->renderer && ep->renderer->IsReady()) {
      ep->renderer->SubmitNv12("audit", reinterpret_cast<const uint8_t*>(f->data),
                               f->size, static_cast<int>(f->width),
                               static_cast<int>(f->height));
    } else {
      std::lock_guard lk(ep->mtx);
      ep->last_cpu_nv12.assign(f->data, f->data + f->size);
      ep->last_cpu_w = static_cast<int>(f->width);
      ep->last_cpu_h = static_cast<int>(f->height);
    }
  }
  ep->video_frames.fetch_add(1);
}

void OnDirectAudio(const char* data, size_t size, const char*, size_t,
                   const char*, size_t, void* ud) {
  auto* ep = static_cast<DirectEndpoint*>(ud);
  if (!data || size < 2) return;
  const auto* pcm = reinterpret_cast<const int16_t*>(data);
  const size_t samples = size / 2;
  double sq = 0.0;
  for (size_t i = 0; i < samples; ++i) {
    double v = pcm[i] / 32768.0;
    sq += v * v;
  }
  double rms = std::sqrt(sq / std::max<size_t>(1, samples));
  double prev = ep->audio_rms_sum.load();
  while (!ep->audio_rms_sum.compare_exchange_weak(prev, prev + rms)) {}
  ep->audio_frames.fetch_add(1);
}

std::string g_lan_ip;

std::string DetectLanIpv4() {
  if (!g_lan_ip.empty()) return g_lan_ip;
  WSADATA wsa{};
  WSAStartup(MAKEWORD(2, 2), &wsa);
  char host[256] = {};
  if (gethostname(host, sizeof(host)) == 0) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host, nullptr, &hints, &res) == 0 && res) {
      for (addrinfo* p = res; p; p = p->ai_next) {
        auto* sin = reinterpret_cast<sockaddr_in*>(p->ai_addr);
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        uint8_t a = (ip >> 24) & 0xFF;
        uint8_t b = (ip >> 16) & 0xFF;
        if (a == 127 || a == 0 || a >= 224) continue;
        if (a == 169 && b == 254) continue;
        if (a == 198 && (b == 18 || b == 19)) continue; // skip Clash/Mihomo fake-ip
        char buf[64] = {};
        if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
          freeaddrinfo(res);
          return buf;
        }
      }
      freeaddrinfo(res);
    }
  }
  return "192.168.2.188";
}

struct DirectSessionPair {
  DirectEndpoint host_ep, ctrl_ep;
  DirectSignalBridge h2c, c2h;
  std::string log_dir;

  bool Start(MiniRtcVideoCodec codec, bool hw_accel, bool add_mic,
             crossdesk::OpenGlVideoRenderer* renderer, const std::string& dir) {
    log_dir = dir;
    ctrl_ep.renderer = renderer;

    auto make_params = [&](DirectEndpoint* ep, bool is_ctrl) {
      MiniRtcParams p{};
      p.use_cfg_file = false;
      std::snprintf(p.log_path, sizeof(p.log_path), "%s", dir.c_str());
      p.hardware_acceleration = hw_accel;
      p.native_video_output = is_ctrl && hw_accel;
      p.enable_srtp = true;
      p.turn_mode = MiniRtcTurnDisabled;
      p.video_content_type = MiniRtcVideoContentType::ScreenContent;
      p.video_quality = MiniRtcVideoQualityHigh;
      p.video_frame_rate = 60;
      p.video_degradation_preference =
          MiniRtcVideoDegradationPreference::MaintainResolution;
      p.desktop_encoding_mode = MiniRtcDesktopEncodingMode::EncoderDefault;
      p.direct_start_bitrate_bps = 12'000'000;
      p.on_receive_video_frame = OnDirectVideo;
      p.on_receive_audio_buffer = OnDirectAudio;
      p.on_connection_status = OnDirectConnStatus;
      p.user_data = ep;
      return p;
    };

    MiniRtcParams hp = make_params(&host_ep, false);
    MiniRtcParams cp = make_params(&ctrl_ep, true);
    host_ep.peer = MiniRtcCreatePeerWithVideoCodec(&hp, dir.c_str(), codec);
    ctrl_ep.peer = MiniRtcCreatePeerWithVideoCodec(&cp, dir.c_str(), codec);
    if (!host_ep.peer || !ctrl_ep.peer) return false;

    MiniRtcAddVideoStream(host_ep.peer, "Display1");
    MiniRtcAddVideoStream(ctrl_ep.peer, "Display1");
    if (add_mic) {
      MiniRtcAddAudioStreamWithContentType(host_ep.peer, crossdesk::kMicrophoneStream,
                                           MiniRtcAudioContentType::Speech);
      MiniRtcAddAudioStreamWithContentType(ctrl_ep.peer, crossdesk::kMicrophoneStream,
                                           MiniRtcAudioContentType::Speech);
    }
    MiniRtcAddDataStream(host_ep.peer, crossdesk::kControlStream, true);
    MiniRtcAddDataStream(ctrl_ep.peer, crossdesk::kControlStream, true);

    h2c.Start(&ctrl_ep);
    c2h.Start(&host_ep);

    const std::string lan_ip = DetectLanIpv4();

    MiniRtcDirectOptions hopt{};
    hopt.struct_size = sizeof(hopt);
    hopt.version = 1;
    hopt.local_id = "H-DIRECT";
    hopt.remote_id = "C-DIRECT";
    hopt.session_id = "lan-direct-audit-1";
    hopt.local_address = lan_ip.c_str();
    hopt.remote_address = lan_ip.c_str();
    hopt.offerer = false;
    hopt.send_signal = OnDirectSendSignal;
    hopt.on_error = OnDirectError;
    hopt.context = &h2c;

    MiniRtcDirectOptions copt{};
    copt.struct_size = sizeof(copt);
    copt.version = 1;
    copt.local_id = "C-DIRECT";
    copt.remote_id = "H-DIRECT";
    copt.session_id = "lan-direct-audit-1";
    copt.local_address = lan_ip.c_str();
    copt.remote_address = lan_ip.c_str();
    copt.offerer = true;
    copt.send_signal = OnDirectSendSignal;
    copt.on_error = OnDirectError;
    copt.context = &c2h;

    if (MiniRtcInitDirectPeer(host_ep.peer, &hopt) != 0) return false;
    if (MiniRtcInitDirectPeer(ctrl_ep.peer, &copt) != 0) return false;
    if (MiniRtcStartDirectSession(host_ep.peer, false) != 0) return false;
    if (MiniRtcStartDirectSession(ctrl_ep.peer, true) != 0) return false;

    for (int i = 0; i < 200; ++i) {
      if (host_ep.connected.load() && ctrl_ep.connected.load()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return false;
  }

  void Stop() {
    h2c.Stop();
    c2h.Stop();
    if (ctrl_ep.peer) {
      MiniRtcCloseDirectSession(ctrl_ep.peer);
      MiniRtcDestroyPeer(&ctrl_ep.peer);
    }
    if (host_ep.peer) {
      MiniRtcCloseDirectSession(host_ep.peer);
      MiniRtcDestroyPeer(&host_ep.peer);
    }
  }
  ~DirectSessionPair() { Stop(); }
};

bool RenderAndCapture(OffscreenGlContext& gl, crossdesk::OpenGlVideoRenderer& r,
                      int out_w, int out_h, int cas_level,
                      std::vector<uint8_t>& out_rgb,
                      const crossdesk::VideoCrop* crop = nullptr) {
  r.SetSharpeningLevel(cas_level);
  if (!gl.BeginFbo(out_w, out_h)) return false;
  const auto outcome = r.RenderLatest("audit", out_w, out_h, 0, 0, false, crop);
  glFinish();
  gl.ReadRgb(out_w, out_h, out_rgb);
  return outcome.result == crossdesk::VideoRenderer::RenderResult::rendered;
}

// ============================================================================
// SUITE 1: All 3 Capture Backends (DXGI + WGC + GDI) + Empirical Settle Tail
// ============================================================================
bool RunSuiteCapture() {
  std::printf("\n=== SUITE 1: Capture Backends (DXGI / WGC / GDI) + 8-Frame Settle Tail ===\n");
  // Dedicated Win32 message-pumping thread owns the tiny visible motion trigger
  // window so DWM/WGC never deadlocks waiting on an unpumped HWND!
  std::atomic<bool> trig_stop{false};
  std::atomic<bool> trig_animate{false};
  std::atomic<bool> trig_ready{false};
  std::thread trig_thread([&]() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HageAuditMotionTrigger2";
    RegisterClassW(&wc);
    const bool activate_trigger = [] {
      const char* value = std::getenv("HAGEDESK_CAPTURE_ACTIVATE_TRIGGER");
      return value && std::string_view(value) == "1";
    }();
    HWND trig = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
                                (activate_trigger ? 0 : WS_EX_NOACTIVATE),
                                wc.lpszClassName, L"Trig", WS_POPUP | WS_VISIBLE,
                                40, 40, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    if (activate_trigger && trig) {
      ShowWindow(trig, SW_SHOW);
      SetForegroundWindow(trig);
    }
    std::printf("[CAPTURE_TRIGGER] active=%d\n", activate_trigger ? 1 : 0);
    trig_ready.store(true);
    int tick = 0;
    while (!trig_stop.load()) {
      MSG msg{};
      while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
      if (trig && trig_animate.load()) {
        HDC dc = GetDC(trig);
        if (dc) {
          RECT rc{0, 0, 64, 64};
          HBRUSH br = CreateSolidBrush(RGB((tick * 37) % 255, (tick * 73) % 255, 200));
          FillRect(dc, &rc, br);
          DeleteObject(br);
          ReleaseDC(trig, dc);
        }
        ++tick;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    if (trig) DestroyWindow(trig);
  });
  while (!trig_ready.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));

  bool dxgi_ok = false, wgc_ok = false, gdi_ok = false;

  // 1a) DXGI Capturer + Empirical 8-Frame Progressive Settle Tail
  {
    std::atomic<int> fps_atomic{60};
    crossdesk::ScreenCapturerDxgi cap(&fps_atomic);
    struct Sample { int64_t t_ms; int fmt; int w; int h; };
    std::mutex smtx;
    std::vector<Sample> samples;
    std::atomic<int> n_nv12{0}, n_bgra{0}, n_cpu{0}, n_ctrl{0};

    int irc = cap.Init(60, [&](unsigned char*, int size, int w, int h, const char*,
                               const MiniRtcNativeVideoFrame* nf) {
      if (w == 0 || h == 0 || size < 0) {
        n_ctrl.fetch_add(1);
        return;
      }
      int fmt = 0;
      if (nf) {
        if (nf->type == MiniRtcNativeVideoFrameD3D11Nv12) { fmt = 1; n_nv12.fetch_add(1); }
        else if (nf->type == MiniRtcNativeVideoFrameD3D11Bgra) { fmt = 2; n_bgra.fetch_add(1); }
        else { fmt = 3; }
      } else {
        n_cpu.fetch_add(1);
      }
      std::lock_guard lk(smtx);
      samples.push_back({NowMs(), fmt, w, h});
    });
    auto displays = cap.GetDisplayInfoList();
    std::printf("[DXGI] Init rc=%d displays=%zu\n", irc, displays.size());
    for (size_t i = 0; i < displays.size(); ++i) {
      std::printf("  Display[%zu]: %s %dx%d\n", i, displays[i].name.c_str(),
                  displays[i].width, displays[i].height);
    }
    int src = (irc == 0) ? cap.Start(false) : -1;
    if (src == 0) {
      trig_animate.store(true);
      std::this_thread::sleep_for(std::chrono::milliseconds(450));
      trig_animate.store(false);
      const int64_t motion_stop_ms = NowMs();
      std::this_thread::sleep_for(std::chrono::milliseconds(2600));
      cap.Stop();
      cap.Destroy();

      std::vector<int64_t> post_ts;
      {
        std::lock_guard lk(smtx);
        for (const auto& s : samples) {
          if (s.t_ms >= motion_stop_ms) post_ts.push_back(s.t_ms - motion_stop_ms);
        }
      }
      int settle_fast = 0;
      int idle_slow = 0;
      std::string deltas_str;
      for (size_t i = 1; i < post_ts.size() && i <= 15; ++i) {
        int64_t dt = post_ts[i] - post_ts[i - 1];
        if (!deltas_str.empty()) deltas_str += ",";
        deltas_str += std::to_string(dt);
        if (dt >= 20 && dt <= 110) ++settle_fast;
        if (dt >= 400) ++idle_slow;
      }
      std::printf("[DXGI] frames=%zu nv12=%d bgra=%d cpu=%d ctrl=%d post_stop=%zu settle_burst=%d idle_gaps=%d deltas_ms=[%s]\n",
                  samples.size(), n_nv12.load(), n_bgra.load(), n_cpu.load(), n_ctrl.load(),
                  post_ts.size(), settle_fast, idle_slow, deltas_str.c_str());
      dxgi_ok = (!samples.empty() && n_nv12.load() > 0 && n_cpu.load() == 0);
    } else {
      std::printf("[DXGI] Start failed rc=%d (likely desktop locked / E_ACCESSDENIED in this session)\n", src);
    }
  }

  // 1b) GDI Fallback Capturer (supports both GPU-surface NV12 and CPU NV12)
  {
    std::atomic<int> fps_atomic{30};
    crossdesk::ScreenCapturerGdi gdi(&fps_atomic);
    std::atomic<int> frames{0};
    std::atomic<int> native_nv12{0};
    std::atomic<int> cpu_frames{0};
    std::atomic<int> non_zero_bytes{0};
    int last_w = 0, last_h = 0;
    int irc = gdi.Init(30, [&](unsigned char* data, int size, int w, int h,
                               const char*, const MiniRtcNativeVideoFrame* nf) {
      if (w == 0 || h == 0 || size < 0) return;
      last_w = w; last_h = h;
      frames.fetch_add(1);
      if (nf && nf->type == MiniRtcNativeVideoFrameD3D11Nv12 &&
          nf->owner != nullptr) {
        native_nv12.fetch_add(1);
        if (non_zero_bytes.load() == 0 && nf->copy_to_nv12 && w > 0 && h > 0) {
          std::vector<uint8_t> tmp(static_cast<size_t>(w) * h * 3 / 2);
          if (nf->copy_to_nv12(nf->owner, tmp.data(), tmp.size()) == 0) {
            int nz = 0;
            for (size_t i = 0; i < std::min<size_t>(tmp.size(), 65536); i += 17)
              if (tmp[i] != 0 && tmp[i] != 128) ++nz;
            non_zero_bytes.store(nz);
          }
        }
      } else if (data && size > 1024) {
        cpu_frames.fetch_add(1);
        if (non_zero_bytes.load() == 0) {
          int nz = 0;
          for (int i = 0; i < std::min(size, 65536); i += 17)
            if (data[i] != 0 && data[i] != 128) ++nz;
          non_zero_bytes.store(nz);
        }
      }
    });
    int src = (irc == 0) ? gdi.Start(true) : -1;
    if (src == 0) {
      trig_animate.store(true);
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      trig_animate.store(false);
      gdi.Stop();
      gdi.Destroy();
      gdi_ok = (frames.load() >= 3 && (native_nv12.load() > 0 || non_zero_bytes.load() > 0));
      std::printf("[GDI] ok=%d res=%dx%d frames=%d native_nv12=%d cpu=%d non_zero_samples=%d\n",
                  gdi_ok ? 1 : 0, last_w, last_h, frames.load(),
                  native_nv12.load(), cpu_frames.load(), non_zero_bytes.load());
    } else {
      std::printf("[GDI] Init=%d Start=%d\n", irc, src);
    }
  }

  // 1c) WGC Plugin Capturer (wgc_plugin.dll) on MTA thread
  {
    std::thread wgc_thread([&]() {
      const HRESULT ro_hr = RoInitialize(RO_INIT_MULTITHREADED);
      std::atomic<int> fps_atomic{60};
      auto wgc = crossdesk::WgcPluginCapturer::Create(&fps_atomic);
      if (!wgc) {
        std::printf("[WGC] wgc_plugin.dll not loaded beside exe\n");
      } else {
        std::atomic<int> frames{0}, native_cnt{0}, cpu_cnt{0}, reset_cnt{0};
        int last_w = 0, last_h = 0;
        std::mutex wm;
        std::vector<int64_t> ts;
        int irc = wgc->Init(60, [&](unsigned char*, int size, int w, int h, const char*,
                                    const MiniRtcNativeVideoFrame* nf) {
          if (w == 0 || h == 0 || size < 0) { reset_cnt.fetch_add(1); return; }
          last_w = w; last_h = h;
          if (nf) native_cnt.fetch_add(1); else cpu_cnt.fetch_add(1);
          frames.fetch_add(1);
          std::lock_guard lk(wm);
          ts.push_back(NowMs());
        });
        int src = (irc == 0) ? wgc->Start(false) : -1;
        if (src == 0) {
          trig_animate.store(true);
          std::this_thread::sleep_for(std::chrono::milliseconds(400));
          trig_animate.store(false);
          const int64_t stop_ms = NowMs();
          std::this_thread::sleep_for(std::chrono::milliseconds(1600));
          wgc->Stop();
          wgc->Destroy();
          std::string ds;
          std::lock_guard lk(wm);
          int post = 0;
          int64_t prev = -1;
          for (auto t : ts) {
            if (t >= stop_ms) {
              if (prev >= 0 && post < 12) {
                if (!ds.empty()) ds += ",";
                ds += std::to_string(t - prev);
              }
              prev = t; ++post;
            }
          }
          std::printf("[WGC] ok=%d res=%dx%d frames=%d resets=%d native=%d cpu=%d post_stop=%d deltas_ms=[%s]\n",
                      frames.load() > 0 ? 1 : 0, last_w, last_h, frames.load(),
                      reset_cnt.load(), native_cnt.load(), cpu_cnt.load(), post, ds.c_str());
          wgc_ok = frames.load() > 0;
        } else {
          std::printf("[WGC] Init=%d Start=%d\n", irc, src);
        }
        wgc.reset();
      }
      if (SUCCEEDED(ro_hr)) RoUninitialize();
    });
    wgc_thread.join();
  }

  trig_stop.store(true);
  trig_thread.join();
  const bool pass = dxgi_ok && wgc_ok && gdi_ok;
  std::printf("[SUITE 1 CAPTURE] %s (dxgi=%d wgc=%d gdi=%d)\n",
              pass ? "PASS" : "FAIL", dxgi_ok, wgc_ok, gdi_ok);
  return pass;
}

// ============================================================================
// Helper: Run single DirectPeer video quality case (any resolution / codec / 444)
// ============================================================================
bool RunVideoDirectCase(OffscreenGlContext& gl, const std::string& label,
                        int W, int H, MiniRtcVideoCodec codec, bool hw_accel,
                        bool color_444, bool test_downscale_1080p,
                        const std::string& log_dir, ImageMetrics* out_m = nullptr) {
  crossdesk::OpenGlVideoRenderer renderer;
  if (!renderer.Setup()) return false;
  renderer.SetSelectedStream("audit");
  DirectSessionPair pair;
  if (!pair.Start(codec, hw_accel, false, &renderer, log_dir)) {
    std::printf("[%s] DirectPeer connect FAILED\n", label.c_str());
    renderer.Teardown();
    return false;
  }
  if (color_444) {
    MiniRtcSetVideoColor444(pair.host_ep.peer, "C-DIRECT", 8, true);
  }

  Microsoft::WRL::ComPtr<ID3D11Device> dev;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
  std::unique_ptr<crossdesk::DxgiNv12Frames> nv12_ring;
  std::unique_ptr<crossdesk::DxgiBgraFrames> bgra_ring;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> bgra_tex;
  if (hw_accel) {
    D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, &dev, &fl, &ctx))) {
      pair.Stop(); renderer.Teardown(); return false;
    }
    nv12_ring = std::make_unique<crossdesk::DxgiNv12Frames>(dev.Get());
    bgra_ring = std::make_unique<crossdesk::DxgiBgraFrames>(dev.Get());
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    dev->CreateTexture2D(&td, nullptr, &bgra_tex);
  }

  std::vector<uint8_t> bgra_cpu, rgb_gt, nv12_cpu;
  RenderSyntheticDesktopBgra(bgra_cpu, rgb_gt, W, H, 0);
  if (hw_accel && bgra_tex) {
    ctx->UpdateSubresource(bgra_tex.Get(), 0, nullptr, bgra_cpu.data(), W * 4, 0);
  } else {
    nv12_cpu.resize(static_cast<size_t>(W) * H * 3 / 2);
    libyuv::ARGBToNV12(bgra_cpu.data(), W * 4,
                       nv12_cpu.data(), W,
                       nv12_cpu.data() + static_cast<size_t>(W) * H, W, W, H);
  }

  std::vector<double> enc_times_ms;
  // Send 60 frames so 4K and H.264 CBR fully converge from initial IDR.
  for (int i = 0; i < 60; ++i) {
    const int64_t t0 = NowUs();
    if (!hw_accel && i < 12) {
      // Slightly vary one corner pixel on first 12 frames so OpenH264 screen-content
      // skip does not drop every frame after frame 1.
      nv12_cpu[0] = static_cast<uint8_t>((i * 17) & 0xFF);
    }
    MiniRtcVideoFrame vf{};
    vf.width = W; vf.height = H;
    vf.size = static_cast<size_t>(W) * H * 3U / 2U;
    vf.captured_timestamp = MiniRtcGetSystemTimeMicros(pair.host_ep.peer);
    Microsoft::WRL::ComPtr<crossdesk::DxgiNv12Frame> f_nv12;
    Microsoft::WRL::ComPtr<crossdesk::DxgiBgraFrame> f_bgra;
    if (hw_accel) {
      if (color_444) {
        f_bgra = bgra_ring->Convert(bgra_tex.Get());
        if (f_bgra) vf.native_frame = f_bgra->Descriptor();
      } else {
        f_nv12 = nv12_ring->Convert(bgra_tex.Get());
        if (f_nv12) vf.native_frame = f_nv12->Descriptor();
      }
    } else {
      vf.data = reinterpret_cast<const char*>(nv12_cpu.data());
    }
    MiniRtcSendVideoFrameToPeer(pair.host_ep.peer, &vf, "Display1", "C-DIRECT", 8);
    enc_times_ms.push_back((NowUs() - t0) / 1000.0);
    if (renderer.HasPendingFrame("audit") && pair.ctrl_ep.last_w.load() > 0) {
      std::vector<uint8_t> tmp;
      RenderAndCapture(gl, renderer, W, H, 0, tmp);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(150));

  std::vector<uint8_t> dec_rgb;
  bool cap_ok = false;
  if (pair.ctrl_ep.last_w.load() == W && pair.ctrl_ep.last_h.load() == H) {
    cap_ok = RenderAndCapture(gl, renderer, W, H, 0, dec_rgb);
  }
  bool downscale_ok = true;
  if (cap_ok && test_downscale_1080p) {
    std::vector<uint8_t> ds_rgb;
    downscale_ok = RenderAndCapture(gl, renderer, 1920, 1080, 1, ds_rgb) &&
                   ds_rgb.size() == 1920 * 1080 * 3;
  }

  bool crop_ok = true;
  double crop_center_y = -1;
  double crop_corner_y = -1;
  int crop_center_max = -1;
  int crop_corner_max = -1;
  if (cap_ok && test_downscale_1080p && W == 3840 && H == 2160) {
    const auto crop_case = [&](int source_x, int source_y, double& psnr_y,
                               int& max_error) {
      constexpr int crop_width = 1920;
      constexpr int crop_height = 1080;
      const crossdesk::VideoCrop crop{source_x, source_y, crop_width, crop_height};
      std::vector<uint8_t> decoded;
      if (!RenderAndCapture(gl, renderer, crop_width, crop_height, 0, decoded, &crop))
        return false;
      std::vector<uint8_t> expected(static_cast<size_t>(crop_width) * crop_height * 3);
      for (int row = 0; row < crop_height; ++row) {
        std::memcpy(expected.data() + static_cast<size_t>(row) * crop_width * 3,
                    dec_rgb.data() + (static_cast<size_t>(source_y + row) * W + source_x) * 3,
                    static_cast<size_t>(crop_width) * 3);
      }
      const auto metrics = CompareRgb(expected, decoded, crop_width, crop_height);
      const auto save_ppm = [&](const char* suffix, const std::vector<uint8_t>& pixels) {
        const auto path = std::filesystem::path(log_dir) /
            (label + "-crop-" + std::to_string(source_x) + "-" +
             std::to_string(source_y) + suffix + ".ppm");
        std::ofstream image(path, std::ios::binary | std::ios::trunc);
        image << "P6\n" << crop_width << ' ' << crop_height << "\n255\n";
        image.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
      };
      save_ppm("-expected", expected);
      save_ppm("-decoded", decoded);
      psnr_y = metrics.psnr_y;
      max_error = 0;
      for (size_t index = 0; index < expected.size(); ++index) {
        max_error = std::max(max_error,
            std::abs(static_cast<int>(expected[index]) - decoded[index]));
      }
      return metrics.psnr_y >= 70.0 && max_error <= 1;
    };
    const bool center_ok = crop_case(960, 540, crop_center_y,
                                     crop_center_max);
    const bool corner_ok = crop_case(1920, 1080, crop_corner_y,
                                     crop_corner_max);
    crop_ok = center_ok && corner_ok;
  }

  ImageMetrics m{};
  if (cap_ok) m = CompareRgb(rgb_gt, dec_rgb, W, H);
  if (out_m) *out_m = m;
  std::vector<double> lats;
  { std::lock_guard lk(pair.ctrl_ep.mtx); lats = pair.ctrl_ep.frame_latencies_ms; }

  const bool fmt_ok = color_444 ? (pair.ctrl_ep.native_yuv444.load() >= 5)
                                : (pair.ctrl_ep.video_frames.load() >= (hw_accel ? 10 : 2));
  const double min_y = (!hw_accel) ? 28.0 : (codec == MiniRtcVideoCodec::H264 ? 31.0 : 34.0);
  const bool quality_ok = cap_ok && downscale_ok && crop_ok && fmt_ok &&
                          m.psnr_y >= min_y &&
                          m.white_err <= 2 &&
                          m.patch_max_err <= (hw_accel ? 4 : 12);
  if (test_downscale_1080p && W == 3840 && H == 2160) {
    std::printf("[%s-CROP] %s centerY=%.2fdB cornerY=%.2fdB center_max=%d corner_max=%d\n",
                label.c_str(), crop_ok ? "PASS" : "FAIL",
                crop_center_y, crop_corner_y, crop_center_max, crop_corner_max);
  }
  std::printf("[%s] %s res=%dx%d(rx=%dx%d) frames=%d(nv12=%d,444=%d,cpu=%d) Y=%.2fdB RGB=%.2fdB patch_max=%d white_err=%d lat_p50=%.1fms enc_p50=%.2fms\n",
              label.c_str(), quality_ok ? "PASS" : "FAIL", W, H,
              pair.ctrl_ep.last_w.load(), pair.ctrl_ep.last_h.load(),
              pair.ctrl_ep.video_frames.load(), pair.ctrl_ep.native_nv12.load(),
              pair.ctrl_ep.native_yuv444.load(), pair.ctrl_ep.cpu_frames.load(),
              m.psnr_y, m.psnr_rgb, m.patch_max_err, m.white_err,
              Percentile(lats, 0.50), Percentile(enc_times_ms, 0.50));

  pair.Stop();
  renderer.Teardown();
  return quality_ok;
}

// ============================================================================
// SUITE 2: 4K (3840x2160) + Non-16-Aligned Resolutions + LAN DirectPeer
// ============================================================================
bool RunSuiteResolutions(OffscreenGlContext& gl, const std::string& log_dir) {
  std::printf("\n=== SUITE 2: 4K + Non-16-Aligned Resolutions over LAN DirectPeer (Zero Signal Server) ===\n");
  bool ok = true;
  ok &= RunVideoDirectCase(gl, "DIRECT-4K-420", 3840, 2160, MiniRtcVideoCodec::H265, true, false, true, log_dir);
  if (MiniRtcSupportsHevc444Encode() && MiniRtcSupportsHevc444Decode()) {
    ok &= RunVideoDirectCase(gl, "DIRECT-4K-444", 3840, 2160, MiniRtcVideoCodec::H265, true, true, true, log_dir);
  }
  ok &= RunVideoDirectCase(gl, "DIRECT-1366x768", 1366, 768, MiniRtcVideoCodec::H265, true, false, false, log_dir);
  ok &= RunVideoDirectCase(gl, "DIRECT-2496x1404", 2496, 1404, MiniRtcVideoCodec::H265, true, false, false, log_dir);
  ok &= RunVideoDirectCase(gl, "DIRECT-640x358", 640, 358, MiniRtcVideoCodec::H265, true, false, false, log_dir);
  std::printf("[SUITE 2 RESOLUTIONS] %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

// ============================================================================
// SUITE 3: Full Codec Matrix (NVENC H.265 / NVENC H.264 / OpenH264 Software)
// ============================================================================
bool RunSuiteCodecs(OffscreenGlContext& gl, const std::string& log_dir) {
  std::printf("\n=== SUITE 3: Full Codec Matrix (NVENC H.265 / NVENC H.264 / OpenH264 Software) ===\n");
  bool ok = true;
  ok &= RunVideoDirectCase(gl, "CODEC-NVENC-H265-420", 2560, 1440, MiniRtcVideoCodec::H265, true, false, false, log_dir);
  if (MiniRtcSupportsHevc444Encode() && MiniRtcSupportsHevc444Decode()) {
    ok &= RunVideoDirectCase(gl, "CODEC-NVENC-H265-444", 2560, 1440, MiniRtcVideoCodec::H265, true, true, false, log_dir);
  }
  ok &= RunVideoDirectCase(gl, "CODEC-NVENC-H264", 2560, 1440, MiniRtcVideoCodec::H264, true, false, false, log_dir);
  ok &= RunVideoDirectCase(gl, "CODEC-OPENH264-SW", 1280, 720, MiniRtcVideoCodec::H264, false, false, false, log_dir);
  std::printf("[SUITE 3 CODECS] %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

// ============================================================================
// SUITE 4: Continuous 60fps High-Motion + 10x Scroll-Start/Stop Endurance
// ============================================================================
bool RunSuiteStress(OffscreenGlContext& gl, const std::string& log_dir) {
  std::printf("\n=== SUITE 4: 60fps Continuous High-Motion + 10x Scroll-Stop Convergence Stress ===\n");
  const int W = 2560, H = 1440;
  crossdesk::OpenGlVideoRenderer renderer;
  if (!renderer.Setup()) return false;
  renderer.SetSelectedStream("audit");
  DirectSessionPair pair;
  if (!pair.Start(MiniRtcVideoCodec::H265, true, false, &renderer, log_dir)) {
    renderer.Teardown();
    return false;
  }

  Microsoft::WRL::ComPtr<ID3D11Device> dev;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
  D3D_FEATURE_LEVEL fl{};
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, &dev, &fl, &ctx))) {
    pair.Stop(); renderer.Teardown(); return false;
  }
  crossdesk::DxgiNv12Frames nv12_ring(dev.Get());
  D3D11_TEXTURE2D_DESC td{};
  td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> bgra_tex;
  dev->CreateTexture2D(&td, nullptr, &bgra_tex);

  // Pre-render 16 scroll offsets so upload+encode runs at true 60fps!
  std::vector<std::vector<uint8_t>> scroll_bgras(16), scroll_gts(16);
  for (int k = 0; k < 16; ++k) {
    RenderSyntheticDesktopBgra(scroll_bgras[k], scroll_gts[k], W, H, k * 12);
  }

  const double rss_before = ProcessWorkingSetMb();
  std::vector<double> submit_ms;
  auto send_one = [&](int slot) {
    const int64_t t0 = NowUs();
    ctx->UpdateSubresource(bgra_tex.Get(), 0, nullptr, scroll_bgras[slot].data(), W * 4, 0);
    auto f = nv12_ring.Convert(bgra_tex.Get());
    if (f) {
      MiniRtcVideoFrame vf{};
      vf.width = W; vf.height = H;
      vf.size = static_cast<size_t>(W) * H * 3U / 2U;
      vf.native_frame = f->Descriptor();
      vf.captured_timestamp = MiniRtcGetSystemTimeMicros(pair.host_ep.peer);
      MiniRtcSendVideoFrameToPeer(pair.host_ep.peer, &vf, "Display1", "C-DIRECT", 8);
    }
    submit_ms.push_back((NowUs() - t0) / 1000.0);
    if (renderer.HasPendingFrame("audit") && pair.ctrl_ep.last_w.load() == W) {
      std::vector<uint8_t> tmp;
      RenderAndCapture(gl, renderer, W, H, 0, tmp);
    }
  };

  // Phase A: 480 frames (~8s) continuous 60fps motion; measure steady-state RSS after 120-frame warmup!
  double rss_warm = rss_before;
  for (int i = 0; i < 480; ++i) {
    const auto t_frame = Clock::now();
    send_one(i % 16);
    if (i == 120) rss_warm = ProcessWorkingSetMb();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t_frame);
    if (elapsed.count() < 16) {
      std::this_thread::sleep_for(std::chrono::milliseconds(16 - elapsed.count()));
    }
  }

  // Phase B: 10 consecutive scroll-start (12 frames) -> abrupt-stop (10 settle frames @ 45ms) cycles!
  double min_cycle_y = 999.0;
  int converged_cycles = 0;
  for (int cyc = 0; cyc < 10; ++cyc) {
    for (int f = 0; f < 12; ++f) {
      send_one((cyc * 3 + f) % 16);
      std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    const int stop_slot = (cyc * 3 + 11) % 16;
    // Now simulate the 8-frame x 45ms settle tail on the stopped frame!
    for (int s = 0; s < 10; ++s) {
      send_one(stop_slot);
      std::this_thread::sleep_for(std::chrono::milliseconds(45));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    std::vector<uint8_t> dec;
    if (RenderAndCapture(gl, renderer, W, H, 0, dec)) {
      auto m = CompareRgb(scroll_gts[stop_slot], dec, W, H);
      min_cycle_y = std::min(min_cycle_y, m.psnr_y);
      if (m.psnr_y >= 35.0) ++converged_cycles;
    }
  }

  const double rss_after = ProcessWorkingSetMb();
  const double rss_steady_delta = rss_after - rss_warm;
  std::vector<double> lats;
  { std::lock_guard lk(pair.ctrl_ep.mtx); lats = pair.ctrl_ep.frame_latencies_ms; }

  const bool pass = pair.ctrl_ep.video_frames.load() >= 450 &&
                    converged_cycles == 10 &&
                    Percentile(submit_ms, 0.95) < 16.7 &&
                    rss_steady_delta < 48.0;
  std::printf("[SUITE 4 STRESS] %s rx_frames=%d cycles_converged=%d/10 min_stop_Y=%.2fdB submit_p50=%.2fms submit_p95=%.2fms e2e_p50=%.1fms e2e_p95=%.1fms rss_warm=%.1fMB rss_after=%.1fMB steady_delta=%.1fMB\n",
              pass ? "PASS" : "FAIL", pair.ctrl_ep.video_frames.load(),
              converged_cycles, min_cycle_y, Percentile(submit_ms, 0.50),
              Percentile(submit_ms, 0.95), Percentile(lats, 0.50),
              Percentile(lats, 0.95), rss_warm, rss_after, rss_steady_delta);

  pair.Stop();
  renderer.Teardown();
  return pass;
}

// ============================================================================
// SUITE 5: Production file_transfer::Session Real Disk Edge Cases
// ============================================================================
bool RunSuiteFileTransfer(const std::filesystem::path& base_dir) {
  std::printf("\n=== SUITE 5: Production file_transfer::Session Real Disk Edge Cases ===\n");
  namespace fs = std::filesystem;
  const fs::path src_dir = base_dir / "ft_src";
  const fs::path dst_dir = base_dir / "ft_dst";
  std::error_code ec;
  fs::remove_all(src_dir, ec);
  fs::remove_all(dst_dir, ec);
  fs::create_directories(src_dir, ec);
  fs::create_directories(dst_dir, ec);

  crossdesk::file_transfer::Session* sender_ptr = nullptr;
  crossdesk::file_transfer::Session* receiver_ptr = nullptr;
  std::vector<crossdesk::file_transfer::ReceiveState> rx_events;

  crossdesk::file_transfer::Session sender(
      [&](const char* stream, const char* data, size_t size) -> int {
        if (std::strcmp(stream, crossdesk::kFileStream) == 0 && receiver_ptr) {
          receiver_ptr->Receive(data, size);
        }
        return 0;
      },
      [](const std::string&, double, bool, const std::string&) {});

  crossdesk::file_transfer::Session receiver(
      [&](const char* stream, const char* data, size_t size) -> int {
        if (std::strcmp(stream, crossdesk::kFileFeedbackStream) == 0 && sender_ptr) {
          sender_ptr->Ack(data, size);
        }
        return 0;
      },
      [](const std::string&, double, bool, const std::string&) {},
      {},
      [&](const crossdesk::file_transfer::ReceiveState& st) {
        rx_events.push_back(st);
      });
  sender_ptr = &sender;
  receiver_ptr = &receiver;
  receiver.SetDirectory(dst_dir);

  auto pump_to_done = [&](int max_iters = 5000) {
    for (int i = 0; i < max_iters && sender.Sending(); ++i) {
      sender.Pump();
      receiver.Pump();
    }
    return sender.Snapshot().status;
  };

  auto write_pattern = [](const fs::path& p, size_t n, uint32_t seed) -> uint64_t {
    std::vector<uint8_t> buf(n);
    uint32_t s = seed;
    for (size_t i = 0; i < n; ++i) { s = s * 1664525u + 1013904223u; buf[i] = static_cast<uint8_t>(s >> 24); }
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (n) ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(n));
    return Fnv1a64(buf.data(), buf.size());
  };
  auto hash_file = [](const fs::path& p, uint64_t& out_size) -> uint64_t {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return 0;
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    out_size = buf.size();
    return Fnv1a64(buf.data(), buf.size());
  };

  // 5a) 0-byte empty file
  const fs::path zero_src = src_dir / "empty_zero.bin";
  write_pattern(zero_src, 0, 1);
  bool ok_zero = sender.Start(zero_src, "empty_zero.bin") &&
                 pump_to_done() == crossdesk::file_transfer::Status::Completed &&
                 fs::exists(dst_dir / "empty_zero.bin") &&
                 fs::file_size(dst_dir / "empty_zero.bin") == 0;
  std::printf("  [5a 0-byte file] %s\n", ok_zero ? "PASS" : "FAIL");

  // 5b) UTF-8 Chinese + spaces + symbols filename (256 KB)
  const std::string zh_name = "测试文档 2026_高清(1).bin";
  const fs::path zh_src = src_dir / fs::u8path(zh_name);
  const uint64_t zh_hash = write_pattern(zh_src, 256 * 1024, 0x12345678u);
  uint64_t zh_rx_size = 0;
  bool ok_zh = sender.Start(zh_src, zh_name) &&
               pump_to_done() == crossdesk::file_transfer::Status::Completed &&
               fs::exists(dst_dir / fs::u8path(zh_name)) &&
               hash_file(dst_dir / fs::u8path(zh_name), zh_rx_size) == zh_hash &&
               zh_rx_size == 256 * 1024;
  std::printf("  [5b UTF-8 Chinese filename 256KB] %s\n", ok_zh ? "PASS" : "FAIL");

  // 5c) Mid-transfer CancelSend + partial cleanup + recovery on next file
  const fs::path big_src = src_dir / "cancel_me_4mb.bin";
  write_pattern(big_src, 4 * 1024 * 1024, 0xAABBCCDDu);
  bool started_big = sender.Start(big_src, "cancel_me_4mb.bin");
  for (int i = 0; i < 8; ++i) sender.Pump(); // Send 8 chunks = 512 KB
  bool cancelled_ok = started_big && sender.CancelSend() &&
                      sender.Snapshot().status == crossdesk::file_transfer::Status::Cancelled &&
                      !fs::exists(dst_dir / "cancel_me_4mb.bin");
  // Verify NO leftover hidden staging dirs/files remain in dst_dir
  int leftover_staging = 0;
  for (const auto& entry : fs::directory_iterator(dst_dir)) {
    const auto fn = entry.path().filename().string();
    if (fn.find(".crossdesk") != std::string::npos || fn.find(".part") != std::string::npos ||
        fn.find("cancel_me_4mb") != std::string::npos) {
      ++leftover_staging;
    }
  }
  const fs::path rec_src = src_dir / "after_cancel.bin";
  const uint64_t rec_hash = write_pattern(rec_src, 128 * 1024, 0x99887766u);
  uint64_t rec_size = 0;
  bool ok_cancel_recover = cancelled_ok && leftover_staging == 0 &&
                           sender.Start(rec_src, "after_cancel.bin") &&
                           pump_to_done() == crossdesk::file_transfer::Status::Completed &&
                           hash_file(dst_dir / "after_cancel.bin", rec_size) == rec_hash;
  std::printf("  [5c Mid-transfer CancelSend + cleanup + recovery] %s (leftover=%d)\n",
              ok_cancel_recover ? "PASS" : "FAIL", leftover_staging);

  // 5d) Multi-file sequential batch (3 files)
  bool ok_batch = true;
  for (int b = 0; b < 3; ++b) {
    std::string nm = "batch_" + std::to_string(b) + ".bin";
    size_t sz = (b + 1) * 90000; // non-aligned sizes
    uint64_t h = write_pattern(src_dir / nm, sz, 1000u + b);
    uint64_t rx_sz = 0;
    bool one = sender.Start(src_dir / nm, nm) &&
               pump_to_done() == crossdesk::file_transfer::Status::Completed &&
               hash_file(dst_dir / nm, rx_sz) == h && rx_sz == sz;
    ok_batch &= one;
  }
  std::printf("  [5d Multi-file 3x batch] %s\n", ok_batch ? "PASS" : "FAIL");

  // 5e) Path-traversal attack rejection/sanitization
  const fs::path trav_src = src_dir / "payload.txt";
  write_pattern(trav_src, 1024, 0xDEADu);
  const fs::path escaped_target = base_dir / "evil_escape.txt";
  fs::remove(escaped_target, ec);
  // Inject a malicious wire filename containing ..\..\evil_escape.txt
  sender.Start(trav_src, "..\\..\\evil_escape.txt");
  pump_to_done();
  bool ok_traversal = !fs::exists(escaped_target);
  std::printf("  [5e Path-traversal escape blocked] %s\n", ok_traversal ? "PASS" : "FAIL");

  // 5f) Relay background file-transfer quota (64 KiB window + 96 KiB/s pacing)
  //     and immediate uncap when upgrading back to P2P/direct.
  bool ok_relay_quota = false;
  {
    const fs::path quota_src = src_dir / "relay_quota.bin";
    const size_t quota_bytes = 256 * 1024;  // 4 x 64 KiB chunks
    const uint64_t quota_hash = write_pattern(quota_src, quota_bytes, 0x5150u);
    std::vector<std::vector<char>> wire_chunks;
    crossdesk::file_transfer::Options relay_opts{};
    relay_opts.max_in_flight_bytes = crossdesk::file_transfer::Session::kRelayMaxInFlightBytes;
    relay_opts.max_send_bytes_per_sec = crossdesk::file_transfer::Session::kRelayMaxSendBytesPerSec;
    crossdesk::file_transfer::Session relay_rx(
        [&](const char*, const char*, size_t) { return 0; }, {});
    relay_rx.SetDirectory(dst_dir);
    crossdesk::file_transfer::Session relay_tx(
        [&](const char*, const char* d, size_t n) {
          wire_chunks.emplace_back(d, d + n);
          return 0;
        },
        {}, relay_opts);
    auto t0 = crossdesk::file_transfer::Session::Clock::now();
    bool started = relay_tx.Start(quota_src, "relay_quota.bin", t0);
    // First pump emits chunk 0 (64 KiB); second pump at t0+1ms must be blocked
    // by both 64 KiB window and 96 KiB/s pacing!
    bool p1 = relay_tx.Pump(t0);
    bool p2_blocked_window = !relay_tx.Pump(t0 + std::chrono::milliseconds(1));
    // Even after ACKing chunk 0 at t0+10ms, pacing must block until ~682ms!
    for (const auto& pkt : wire_chunks) relay_rx.Receive(pkt.data(), pkt.size(), t0 + std::chrono::milliseconds(10));
    wire_chunks.clear();
    crossdesk::FileTransferAck ack0{crossdesk::kFileAckMagic, relay_tx.Snapshot().id, 65536, quota_bytes, 0};
    relay_tx.Ack(reinterpret_cast<const char*>(&ack0), sizeof(ack0), t0 + std::chrono::milliseconds(10));
    bool p3_blocked_pace = !relay_tx.Pump(t0 + std::chrono::milliseconds(100));
    bool p4_after_pace = relay_tx.Pump(t0 + std::chrono::milliseconds(750));
    // Switching back to P2P (unlimited) must immediately unblock next chunk!
    relay_tx.SetRateLimit(crossdesk::file_transfer::Session::kDefaultMaxInFlightBytes, 0);
    bool p5_uncapped = relay_tx.Pump(t0 + std::chrono::milliseconds(751));
    bool p6_uncapped = relay_tx.Pump(t0 + std::chrono::milliseconds(751));
    for (const auto& pkt : wire_chunks) relay_rx.Receive(pkt.data(), pkt.size(), t0 + std::chrono::milliseconds(760));
    uint64_t rx_sz = 0;
    ok_relay_quota = started && p1 && p2_blocked_window && p3_blocked_pace &&
                     p4_after_pace && p5_uncapped && p6_uncapped &&
                     hash_file(dst_dir / "relay_quota.bin", rx_sz) == quota_hash &&
                     rx_sz == quota_bytes;
    std::printf("  [5f Relay quota (64KiB/96KiBps) + P2P uncap] %s (p1=%d win_blk=%d pace_blk=%d paced=%d uncap=%d/%d)\n",
                ok_relay_quota ? "PASS" : "FAIL", p1, p2_blocked_window, p3_blocked_pace,
                p4_after_pace, p5_uncapped, p6_uncapped);
  }

  fs::remove_all(src_dir, ec);
  fs::remove_all(dst_dir, ec);
  const bool pass = ok_zero && ok_zh && ok_cancel_recover && ok_batch && ok_traversal && ok_relay_quota;
  std::printf("[SUITE 5 FILE_TRANSFER] %s\n", pass ? "PASS" : "FAIL");
  return pass;
}

// ============================================================================
// SUITE 6: Reverse Microphone (kMicrophoneStream) Controller -> Host
// ============================================================================
bool RunSuiteMicrophone(const std::string& log_dir) {
  std::printf("\n=== SUITE 6: Reverse Microphone (kMicrophoneStream) Controller -> Host ===\n");
  DirectSessionPair pair;
  if (!pair.Start(MiniRtcVideoCodec::H265, true, true, nullptr, log_dir)) {
    std::printf("[SUITE 6 MICROPHONE] FAIL (DirectPeer connect failed)\n");
    return false;
  }
  // Generate 100 frames (1.0s) of 48kHz mono 16-bit 440Hz sine wave (10ms = 480 samples = 960 bytes)
  constexpr int kSampleRate = 48000;
  constexpr int kFrameSamples = 480;
  std::vector<int16_t> pcm(kFrameSamples);
  int phase = 0;
  for (int f = 0; f < 100; ++f) {
    for (int i = 0; i < kFrameSamples; ++i) {
      pcm[i] = static_cast<int16_t>(
          16000.0 * std::sin(2.0 * 3.141592653589793 * 440.0 * (phase++) / kSampleRate));
    }
    MiniRtcAudioFrame af{};
    af.data = reinterpret_cast<const char*>(pcm.data());
    af.size = pcm.size() * sizeof(int16_t);
    af.captured_timestamp = MiniRtcGetSystemTimeMicros(pair.ctrl_ep.peer);
    MiniRtcSendAudioFrameToPeer(pair.ctrl_ep.peer, &af,
                                crossdesk::kMicrophoneStream, "H-DIRECT", 8);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(250));
  const int rx_frames = pair.host_ep.audio_frames.load();
  const double avg_rms = rx_frames > 0 ? (pair.host_ep.audio_rms_sum.load() / rx_frames) : 0.0;
  const bool pass = rx_frames >= 60 && avg_rms >= 0.10;
  std::printf("[SUITE 6 MICROPHONE] %s rx_frames=%d/100 avg_rms=%.3f\n",
              pass ? "PASS" : "FAIL", rx_frames, avg_rms);
  pair.Stop();
  return pass;
}

// ============================================================================
// SUITE 7: View-Only & SessionPermissionsGuard Monotonicity
// ============================================================================
bool RunSuitePermissions() {
  std::printf("\n=== SUITE 7: View-Only & SessionPermissionsGuard Monotonicity ===\n");
  hagedesk::SessionPermissionsGuard g;
  const std::string peer = "peer-123";
  bool ok = true;
  ok &= g.Allows(peer, hagedesk::kPermKeyboardMouse);
  ok &= g.Allows(peer, hagedesk::kPermClipboard);
  ok &= g.Allows(peer, hagedesk::kPermFileTransfer);
  ok &= g.Allows(peer, hagedesk::kPermAudio);
  ok &= g.Allows(peer, hagedesk::kPermPrivacyScreen);

  // Controller voluntarily downgrades to View-Only
  g.RestrictMask(peer, hagedesk::kPermViewOnly);
  ok &= g.Allows(peer, hagedesk::kPermAudio);
  ok &= !g.Allows(peer, hagedesk::kPermKeyboardMouse);
  ok &= !g.Allows(peer, hagedesk::kPermClipboard);
  ok &= !g.Allows(peer, hagedesk::kPermFileTransfer);
  ok &= !g.Allows(peer, hagedesk::kPermPrivacyScreen);
  ok &= !g.Allows(peer, hagedesk::kPermRestartPower);

  // Controller attempts malicious re-escalation via RestrictMask(kPermAll) -> MUST NOT ESCALATE!
  g.RestrictMask(peer, hagedesk::kPermAll);
  ok &= !g.Allows(peer, hagedesk::kPermKeyboardMouse);
  ok &= !g.Allows(peer, hagedesk::kPermFileTransfer);

  // Host-authoritative restore via SetMask + Clear
  g.SetMask(peer, hagedesk::kPermAll);
  ok &= g.Allows(peer, hagedesk::kPermKeyboardMouse);
  g.Clear(peer);
  ok &= g.GetMask(peer) == hagedesk::kPermAll;

  std::printf("[SUITE 7 PERMISSIONS] %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

// ============================================================================
// SUITE 8: Real Windows ConPTY TerminalService + 8KB Reconnect Replay + Isolation
// ============================================================================
bool RunSuiteTerminal() {
  std::printf("\n=== SUITE 8: Real Windows ConPTY TerminalService + Replay + Isolation ===\n");
  hagedesk::TerminalService term;
  std::mutex mtx;
  std::string out_peer1, replay_peer1, out_peer2;
  bool opened1 = false, replayed1 = false;

  term.SetSendCallback([&](const std::string& rid, const std::string& payload) {
    auto j = nlohmann::json::parse(payload, nullptr, false);
    if (!j.is_object()) return;
    std::string op = j.value("op", "");
    std::string b64 = j.value("data_b64", "");
    auto bytes = hagedesk::Base64DecodeBytes(b64);
    std::string txt(bytes.begin(), bytes.end());
    std::lock_guard lk(mtx);
    if (rid == "ctrl-1") {
      if (op == "opened") {
        if (!opened1) opened1 = true;
        else { replayed1 = true; replay_peer1 += txt; }
      } else if (op == "output") {
        out_peer1 += txt;
      }
    } else if (rid == "ctrl-2") {
      if (op == "output" || op == "opened") out_peer2 += txt;
    }
  });

  // 1) Open ConPTY cmd.exe for ctrl-1
  term.HandleHostMessage("ctrl-1", R"({"type":"hage_terminal","op":"open","session_id":"s1","cols":100,"rows":30,"shell":"cmd"})");
  std::this_thread::sleep_for(std::chrono::milliseconds(400));

  // 2) Send command & verify live output
  const std::string cmd = "echo HAGEDESK_CONPTY_TOKEN_2026\r\n";
  nlohmann::json inp = {
      {"type", "hage_terminal"}, {"op", "input"}, {"session_id", "s1"},
      {"data_b64", hagedesk::Base64EncodeBytes(
          reinterpret_cast<const uint8_t*>(cmd.data()), cmd.size())}};
  term.HandleHostMessage("ctrl-1", inp.dump());
  for (int i = 0; i < 40; ++i) {
    { std::lock_guard lk(mtx); if (out_peer1.find("HAGEDESK_CONPTY_TOKEN_2026") != std::string::npos) break; }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  // 3) Resize ConPTY
  term.HandleHostMessage("ctrl-1", R"({"type":"hage_terminal","op":"resize","session_id":"s1","cols":120,"rows":40})");

  // 4) Reconnect replay: re-send op="open" on same active session_id -> must receive 8KB replay buffer!
  term.HandleHostMessage("ctrl-1", R"({"type":"hage_terminal","op":"open","session_id":"s1","cols":120,"rows":40})");
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  // 5) Per-controller isolation: ctrl-2 opens "s1" -> must NOT receive ctrl-1's replay secret!
  term.HandleHostMessage("ctrl-2", R"({"type":"hage_terminal","op":"open","session_id":"s1","cols":100,"rows":30,"shell":"cmd"})");
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  // 6) DetachController cleanly closes ctrl-1's session
  term.DetachController("ctrl-1");

  bool ok_output = false, ok_replay = false, ok_isolated = false;
  {
    std::lock_guard lk(mtx);
    ok_output = out_peer1.find("HAGEDESK_CONPTY_TOKEN_2026") != std::string::npos;
    ok_replay = replayed1 && (replay_peer1.find("HAGEDESK_CONPTY_TOKEN_2026") != std::string::npos);
    ok_isolated = out_peer2.find("HAGEDESK_CONPTY_TOKEN_2026") == std::string::npos;
  }

  term.ShutdownAll();
  const bool pass = opened1 && ok_output && ok_replay && ok_isolated;
  std::printf("[SUITE 8 TERMINAL] %s (opened=%d output=%d replay_8kb=%d peer_isolated=%d)\n",
              pass ? "PASS" : "FAIL", opened1, ok_output, ok_replay, ok_isolated);
  return pass;
}

// ============================================================================
// SUITE 9: TCP PortForwardMux (256KB Flow Control + Reverse-SSRF Block)
// ============================================================================
bool RunSuitePortForward() {
  std::printf("\n=== SUITE 9: TCP PortForwardMux (256KB Flow Control + Reverse-SSRF Block) ===\n");
  WSADATA wsa{};
  WSAStartup(MAKEWORD(2, 2), &wsa);

  // Spin up local TCP echo server on ephemeral port
  SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = 0;
  if (bind(srv, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0 || listen(srv, 4) != 0) {
    closesocket(srv);
    return false;
  }
  int slen = sizeof(sa);
  getsockname(srv, reinterpret_cast<sockaddr*>(&sa), &slen);
  const int echo_port = ntohs(sa.sin_port);

  // Pick a free local listen port for PortForwardMux
  SOCKET probe_s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in pa{};
  pa.sin_family = AF_INET; pa.sin_addr.s_addr = htonl(INADDR_LOOPBACK); pa.sin_port = 0;
  bind(probe_s, reinterpret_cast<sockaddr*>(&pa), sizeof(pa));
  int plen = sizeof(pa);
  getsockname(probe_s, reinterpret_cast<sockaddr*>(&pa), &plen);
  const int fwd_port = ntohs(pa.sin_port);
  closesocket(probe_s);

  std::atomic<bool> echo_stop{false};
  std::atomic<int> accepted_conns{0};
  std::thread echo_thread([&]() {
    while (!echo_stop.load()) {
      fd_set rfds; FD_ZERO(&rfds); FD_SET(srv, &rfds);
      timeval tv{0, 100000};
      if (select(0, &rfds, nullptr, nullptr, &tv) > 0) {
        SOCKET c = accept(srv, nullptr, nullptr);
        if (c != INVALID_SOCKET) {
          accepted_conns.fetch_add(1);
          std::thread([c]() {
            char buf[8192];
            for (;;) {
              int r = recv(c, buf, sizeof(buf), 0);
              if (r <= 0) break;
              int off = 0;
              while (off < r) {
                int w = send(c, buf + off, r - off, 0);
                if (w <= 0) break;
                off += w;
              }
            }
            closesocket(c);
          }).detach();
        }
      }
    }
  });

  hagedesk::PortForwardMux ctrl_mux, host_mux;
  // Wire reliable frame pipe between ctrl_mux and host_mux (async queue to prevent reentrant lock)
  std::mutex q_mtx;
  std::vector<std::pair<bool, std::string>> pipe_q;
  std::atomic<bool> pipe_stop{false};
  ctrl_mux.SetSendCallback([&](const std::string&, const std::string& j) {
    std::lock_guard lk(q_mtx);
    pipe_q.push_back({true, j});
  });
  host_mux.SetSendCallback([&](const std::string&, const std::string& j) {
    std::lock_guard lk(q_mtx);
    pipe_q.push_back({false, j});
  });
  std::thread pipe_thread([&]() {
    while (!pipe_stop.load()) {
      std::vector<std::pair<bool, std::string>> batch;
      { std::lock_guard lk(q_mtx); batch.swap(pipe_q); }
      for (const auto& [to_host, msg] : batch) {
        if (to_host) host_mux.HandleFrame("peer", msg, true);
        else ctrl_mux.HandleFrame("peer", msg, false);
      }
      if (batch.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });

  bool started = ctrl_mux.StartLocalForward("peer", fwd_port, "127.0.0.1", echo_port);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  // Connect TCP client to fwd_port and echo 256 KB (>4x 64KB initial window!)
  constexpr size_t kBytes = 256 * 1024;
  std::vector<uint8_t> tx(kBytes), rx;
  uint32_t s = 0x55AA1234u;
  for (size_t i = 0; i < kBytes; ++i) { s = s * 1664525u + 1013904223u; tx[i] = static_cast<uint8_t>(s >> 24); }

  SOCKET cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in ca{};
  ca.sin_family = AF_INET; ca.sin_addr.s_addr = htonl(INADDR_LOOPBACK); ca.sin_port = htons(fwd_port);
  bool conn_ok = started && connect(cli, reinterpret_cast<sockaddr*>(&ca), sizeof(ca)) == 0;
  bool echo_ok = false;
  if (conn_ok) {
    std::thread sender_t([&]() {
      size_t sent = 0;
      while (sent < kBytes) {
        int n = send(cli, reinterpret_cast<const char*>(tx.data() + sent),
                     static_cast<int>(std::min<size_t>(16384, kBytes - sent)), 0);
        if (n <= 0) break;
        sent += n;
      }
    });
    rx.reserve(kBytes);
    char rbuf[8192];
    const auto t0 = Clock::now();
    while (rx.size() < kBytes &&
           std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - t0).count() < 10) {
      int n = recv(cli, rbuf, sizeof(rbuf), 0);
      if (n <= 0) break;
      rx.insert(rx.end(), reinterpret_cast<uint8_t*>(rbuf), reinterpret_cast<uint8_t*>(rbuf) + n);
    }
    sender_t.join();
    echo_ok = (rx.size() == kBytes && Fnv1a64(rx.data(), rx.size()) == Fnv1a64(tx.data(), tx.size()));
  }
  closesocket(cli);

  // Reverse-SSRF security test: host tries to open connection into controller's localhost echo server!
  const int conns_before = accepted_conns.load();
  nlohmann::json evil_open = {
      {"type", "hage_tunnel"}, {"op", "open"}, {"ch", 9999},
      {"host", "127.0.0.1"}, {"port", echo_port}};
  ctrl_mux.HandleFrame("peer", evil_open.dump(), /*allow_inbound_open=*/false);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  const bool ssrf_blocked = (accepted_conns.load() == conns_before);

  ctrl_mux.ShutdownAll();
  host_mux.ShutdownAll();
  pipe_stop.store(true);
  pipe_thread.join();
  echo_stop.store(true);
  echo_thread.join();
  closesocket(srv);

  const bool pass = conn_ok && echo_ok && ssrf_blocked;
  std::printf("[SUITE 9 PORT_FORWARD] %s (256KB_echo=%d rx=%zu ssrf_blocked=%d)\n",
              pass ? "PASS" : "FAIL", echo_ok, rx.size(), ssrf_blocked);
  return pass;
}

// ============================================================================
// SUITE 10: ClipboardImage + ConfigCenter Persistence + LanAuthLimiter
// ============================================================================
bool RunSuiteMisc(const std::filesystem::path& base_dir) {
  std::printf("\n=== SUITE 10: ClipboardImage + ConfigCenter Persistence + LanAuthLimiter ===\n");
  // 10a) ClipboardImage PNG encode/decode + >8MiB rejection
  hagedesk::ClipboardImagePayload img;
  img.format = "png";
  img.bytes = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 1, 2, 3, 4, 5, 6, 7, 8};
  auto enc = hagedesk::EncodeClipboardImageFrame(img);
  auto dec = hagedesk::DecodeClipboardImageFrame(enc);
  hagedesk::ClipboardImagePayload huge;
  huge.format = "png";
  huge.bytes.assign(hagedesk::kMaxClipboardImageBytes + 1024, 0x42);
  bool ok_clip = dec.has_value() && dec->format == "png" && dec->bytes == img.bytes &&
                 hagedesk::EncodeClipboardImageFrame(huge).empty();
  std::printf("  [10a ClipboardImage + 8MiB limit] %s\n", ok_clip ? "PASS" : "FAIL");

  // 10b) ConfigCenter persistence round-trip
  const auto ini_path = (base_dir / "audit_config.ini").string();
  std::error_code ec;
  std::filesystem::remove(ini_path, ec);
  {
    crossdesk::ConfigCenter cc(ini_path);
    cc.SetControllerColor444(true);
    cc.SetVideoSharpeningLevel(2);
    cc.SetVideoEncodeFormat(crossdesk::ConfigCenter::VIDEO_ENCODE_FORMAT::H265);
    cc.SetTurnMode(crossdesk::ConfigCenter::TURN_MODE::FORCE_UDP);
    cc.SetServerEndpoint("desk.hage.pw", 9099);
    cc.SetFileTransferSavePath("C:\\HageDeskDownloads");
    cc.SetFileBrowserLastPath(false, "", "C:\\Users\\admin\\Desktop");
    cc.SetFileBrowserLastPath(true, "peer-1", "D:\\Projects\\HageDesk");
    cc.SetFileBrowserFavorites(false, "",
        {"C:\\Users\\admin\\Desktop", "D:\\Work"});
    cc.SetFileBrowserFavorites(true, "peer-1", {"D:\\Projects\\HageDesk"});
    cc.SetLastPresentedRelease("1.2.6");
    cc.SetPortableServicePromptSuppressed(true);
    cc.SetClipboardSyncEnabled(false);
    cc.SetControllerVideoPreference(2, 60, 2);
  }
  bool ok_cfg = false;
  {
    crossdesk::ConfigCenter cc2(ini_path);
    ok_cfg = cc2.IsControllerColor444Enabled() &&
             cc2.GetVideoSharpeningLevel() == 2 &&
             cc2.GetVideoEncodeFormat() == crossdesk::ConfigCenter::VIDEO_ENCODE_FORMAT::H265 &&
             cc2.GetTurnMode() == crossdesk::ConfigCenter::TURN_MODE::FORCE_UDP &&
             cc2.GetSignalServerHost() == "desk.hage.pw" &&
             cc2.GetSignalServerPort() == 9099 &&
             cc2.GetFileTransferSavePath() == "C:\\HageDeskDownloads" &&
             cc2.GetFileBrowserLastPath(false, "") == "C:\\Users\\admin\\Desktop" &&
             cc2.GetFileBrowserLastPath(true, "peer-1") == "D:\\Projects\\HageDesk" &&
             cc2.GetFileBrowserLastPath(true, "unknown").empty() &&
             cc2.GetFileBrowserFavorites(false, "") ==
                 std::vector<std::string>{"C:\\Users\\admin\\Desktop", "D:\\Work"} &&
             cc2.GetFileBrowserFavorites(true, "peer-1") ==
                 std::vector<std::string>{"D:\\Projects\\HageDesk"} &&
             cc2.GetFileBrowserFavorites(true, "unknown").empty() &&
             cc2.GetLastPresentedRelease() == "1.2.6" &&
             cc2.IsPortableServicePromptSuppressed() &&
             !cc2.IsClipboardSyncEnabled();
  }
  std::filesystem::remove(ini_path, ec);
  std::printf("  [10b ConfigCenter reload persistence] %s\n", ok_cfg ? "PASS" : "FAIL");

  // 10c) LanAuthLimiter brute-force lockout & window recovery
  auto fake_now = Clock::now();
  crossdesk::lan::DeviceAuthLimiter limiter([&]() { return fake_now; }, 20, 5);
  bool ok_auth = true;
  for (int i = 0; i < 5; ++i) {
    auto r = limiter.Verify("192.168.1.50", "host-1", []() { return false; });
    ok_auth &= (!r.authenticated && r.retry_after == 0);
  }
  // 6th attempt must be rate-limited even with a valid password!
  auto locked = limiter.Verify("192.168.1.50", "host-1", []() { return true; });
  ok_auth &= (!locked.authenticated && locked.retry_after > 0);
  // Advance past lockout window -> valid password must succeed!
  fake_now += std::chrono::seconds(901);
  auto unlocked = limiter.Verify("192.168.1.50", "host-1", []() { return true; });
  ok_auth &= (unlocked.authenticated && unlocked.retry_after == 0);
  std::printf("  [10c LanAuthLimiter brute-force lockout] %s (retry_after=%ds)\n",
              ok_auth ? "PASS" : "FAIL", locked.retry_after);

  const bool pass = ok_clip && ok_cfg && ok_auth;
  std::printf("[SUITE 10 MISC] %s\n", pass ? "PASS" : "FAIL");
  return pass;
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  setvbuf(stderr, nullptr, _IONBF, 0);
  std::string suite = "all";
  std::string out_dir = ".";
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a.rfind("--suite=", 0) == 0) suite = a.substr(8);
    else if (a.rfind("--out=", 0) == 0) out_dir = a.substr(6);
    else if (a.rfind("--lan-ip=", 0) == 0) g_lan_ip = a.substr(9);
  }
  std::filesystem::create_directories(out_dir);
  crossdesk::InitLogger(out_dir);
  MiniRtcConfigureLogging(MiniRtcLogWarn, nullptr, nullptr);

  auto want = [&](const char* name) { return suite == "all" || suite == name; };

  OffscreenGlContext gl;
  const bool need_gl = want("resolutions") || want("codecs") || want("stress");
  if (need_gl && !gl.Init()) {
    std::fprintf(stderr, "FATAL: Offscreen OpenGL context init failed\n");
    return 2;
  }

  int passed = 0, failed = 0;
  auto run = [&](const char* name, auto fn) {
    if (!want(name)) return;
    if (fn()) ++passed; else ++failed;
  };

  run("capture", [&]() { return RunSuiteCapture(); });
  run("resolutions", [&]() { return RunSuiteResolutions(gl, out_dir); });
  run("codecs", [&]() { return RunSuiteCodecs(gl, out_dir); });
  run("stress", [&]() { return RunSuiteStress(gl, out_dir); });
  run("file", [&]() { return RunSuiteFileTransfer(out_dir); });
  run("mic", [&]() { return RunSuiteMicrophone(out_dir); });
  run("perm", [&]() { return RunSuitePermissions(); });
  run("terminal", [&]() { return RunSuiteTerminal(); });
  run("portfwd", [&]() { return RunSuitePortForward(); });
  run("misc", [&]() { return RunSuiteMisc(out_dir); });

  std::printf("\n========================================\n");
  std::printf("AUDIT SUMMARY: passed=%d failed=%d\n", passed, failed);
  std::printf("========================================\n");
  return failed == 0 ? 0 : 1;
}
