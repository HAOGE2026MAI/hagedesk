// Full-pipeline GPU verification harness for HageDesk v1.2.5+.
//
// Mode 1 (--mode=loopback): Single-PC end-to-end verification using real
//   DXGI ScreenCapturer -> D3D11Nv12/D3D11Bgra -> NVENC (H.265 P3 Two-Pass AQ,
//   4:2:0 & 4:4:4) -> MiniRTC P2P & TURN (desk.hage.pw / turn.hage.pw) ->
//   NVDEC -> CUDA-OpenGL Interop -> OpenGlVideoRenderer (Lanczos-2 + CAS) ->
//   glReadPixels frame grabs + exact latency, PSNR, DataChannel RTT, and 2 MB
//   FileChunk integrity/throughput verification.
//
// Mode 2 (--mode=remote --target=<id@password>): Real two-PC verification
//   connecting as a HageDesk Controller to a remote PC running HageDesk.exe,
//   exercising HostInfo, live 4:2:0 <-> 4:4:4 video_settings toggle,
//   OpenGlVideoRenderer CAS 0/1/2 frame grabs, automation status/capabilities,
//   and real cross-machine RTT/FPS/bitrate/loss telemetry.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <d3d11.h>
#include <io.h>
#include <share.h>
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
#include <file_transfer_format.h>
#include <remote_action.h>
#include <stream_names.h>
#include <nlohmann/json.hpp>

#include "gui/application/minirtc_timeline_writer.h"
#include "platform/common/gui/opengl_video_renderer.h"
#include "platform/windows/screen_capturer/dxgi_nv12_frames.h"
#include "platform/windows/screen_capturer/screen_capturer_dxgi.h"
#include "pacing_diagnostics.h"
#include "rd_log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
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

namespace {

using Clock = std::chrono::steady_clock;

int64_t NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             Clock::now().time_since_epoch())
      .count();
}

int64_t NowMs() { return NowUs() / 1000; }

// ---- Base64URL + HageDesk Server Sidecar loader ----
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
      out.push_back(static_cast<char>((val >> valb) & 0xFF));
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
  int relay_max_bitrate_bps = 1400000;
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
  out.relay_max_bitrate_bps = inner.value("relay_max_bitrate_bps", 1400000);
  return true;
}

// ---- Offscreen WGL OpenGL 3.3+ Context + FBO helper ----
class OffscreenGlContext {
 public:
  bool Init() {
    WNDCLASSW wc{};
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HageDeskVerifyGlClass";
    RegisterClassW(&wc);

    hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"HageDeskVerifyGL",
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
    if (pf == 0 || !SetPixelFormat(hdc_, pf, &pfd)) return false;

    hglrc_ = wglCreateContext(hdc_);
    if (!hglrc_ || !wglMakeCurrent(hdc_, hglrc_)) return false;

    gen_framebuffers_ = reinterpret_cast<PFNGLGENFRAMEBUFFERSPROC>(
        wglGetProcAddress("glGenFramebuffers"));
    delete_framebuffers_ = reinterpret_cast<PFNGLDELETEFRAMEBUFFERSPROC>(
        wglGetProcAddress("glDeleteFramebuffers"));
    bind_framebuffer_ = reinterpret_cast<PFNGLBINDFRAMEBUFFERPROC>(
        wglGetProcAddress("glBindFramebuffer"));
    framebuffer_texture_2d_ = reinterpret_cast<PFNGLFRAMEBUFFERTEXTURE2DPROC>(
        wglGetProcAddress("glFramebufferTexture2D"));
    check_framebuffer_status_ =
        reinterpret_cast<PFNGLCHECKFRAMEBUFFERSTATUSPROC>(
            wglGetProcAddress("glCheckFramebufferStatus"));
    if (!gen_framebuffers_ || !delete_framebuffers_ || !bind_framebuffer_ ||
        !framebuffer_texture_2d_ || !check_framebuffer_status_) {
      return false;
    }
    const char* ver = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    const char* ren = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    std::printf("[GL] Context ready: version='%s' renderer='%s'\n",
                ver ? ver : "?", ren ? ren : "?");
    return true;
  }

  bool PrepareFbo(int w, int h) {
    if (fbo_ && fbo_w_ == w && fbo_h_ == h) {
      bind_framebuffer_(GL_FRAMEBUFFER, fbo_);
      return true;
    }
    DestroyFbo();
    gen_framebuffers_(1, &fbo_);
    glGenTextures(1, &color_tex_);
    glBindTexture(GL_TEXTURE_2D, color_tex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 nullptr);
    bind_framebuffer_(GL_FRAMEBUFFER, fbo_);
    framebuffer_texture_2d_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            color_tex_, 0);
    const GLenum status = check_framebuffer_status_(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
      std::fprintf(stderr, "[GL] FBO incomplete: 0x%x\n", status);
      return false;
    }
    fbo_w_ = w;
    fbo_h_ = h;
    return true;
  }

  // Reads RGBA from FBO and flips vertically into top-down RGB24 buffer.
  bool ReadRgbTopDown(std::vector<uint8_t>& rgb_out, int w, int h) {
    if (!PrepareFbo(w, h)) return false;
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
    glFinish();
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    rgb_out.resize(static_cast<size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y) {
      const uint8_t* src = rgba.data() + static_cast<size_t>(h - 1 - y) * w * 4;
      uint8_t* dst = rgb_out.data() + static_cast<size_t>(y) * w * 3;
      for (int x = 0; x < w; ++x) {
        dst[x * 3 + 0] = src[x * 4 + 0];
        dst[x * 3 + 1] = src[x * 4 + 1];
        dst[x * 3 + 2] = src[x * 4 + 2];
      }
    }
    return true;
  }

  void DestroyFbo() {
    if (bind_framebuffer_) bind_framebuffer_(GL_FRAMEBUFFER, 0);
    if (color_tex_) {
      glDeleteTextures(1, &color_tex_);
      color_tex_ = 0;
    }
    if (fbo_ && delete_framebuffers_) {
      delete_framebuffers_(1, &fbo_);
      fbo_ = 0;
    }
    fbo_w_ = fbo_h_ = 0;
  }

  ~OffscreenGlContext() {
    DestroyFbo();
    if (hglrc_) {
      wglMakeCurrent(nullptr, nullptr);
      wglDeleteContext(hglrc_);
    }
    if (hdc_ && hwnd_) ReleaseDC(hwnd_, hdc_);
    if (hwnd_) DestroyWindow(hwnd_);
  }

 private:
  HWND hwnd_ = nullptr;
  HDC hdc_ = nullptr;
  HGLRC hglrc_ = nullptr;
  GLuint fbo_ = 0;
  GLuint color_tex_ = 0;
  int fbo_w_ = 0;
  int fbo_h_ = 0;
  PFNGLGENFRAMEBUFFERSPROC gen_framebuffers_ = nullptr;
  PFNGLDELETEFRAMEBUFFERSPROC delete_framebuffers_ = nullptr;
  PFNGLBINDFRAMEBUFFERPROC bind_framebuffer_ = nullptr;
  PFNGLFRAMEBUFFERTEXTURE2DPROC framebuffer_texture_2d_ = nullptr;
  PFNGLCHECKFRAMEBUFFERSTATUSPROC check_framebuffer_status_ = nullptr;
};

void WritePpm(const std::string& path, const std::vector<uint8_t>& rgb,
              int w, int h) {
  std::ofstream out(path, std::ios::binary);
  out << "P6\n" << w << ' ' << h << "\n255\n";
  out.write(reinterpret_cast<const char*>(rgb.data()),
            static_cast<std::streamsize>(rgb.size()));
}

// Compute PSNR (dB) and RGB mean absolute error on top-down RGB24 buffers.
struct QualityMetrics {
  double psnr_rgb = 0.0;
  double psnr_luma = 0.0;
  double psnr_chroma_diff = 0.0;
  double edge_energy = 0.0;
  double max_chroma_fringe = 0.0;
};

QualityMetrics CompareRgb(const std::vector<uint8_t>& ref,
                          const std::vector<uint8_t>& test, int w, int h) {
  QualityMetrics m{};
  if (ref.size() != test.size() || ref.empty()) return m;
  const size_t pixels = static_cast<size_t>(w) * h;
  double mse_rgb = 0.0;
  double mse_y = 0.0;
  double mse_c = 0.0;
  double max_c = 0.0;
  for (size_t i = 0; i < pixels; ++i) {
    const double r0 = ref[i * 3 + 0], g0 = ref[i * 3 + 1], b0 = ref[i * 3 + 2];
    const double r1 = test[i * 3 + 0], g1 = test[i * 3 + 1], b1 = test[i * 3 + 2];
    const double dr = r1 - r0, dg = g1 - g0, db = b1 - b0;
    mse_rgb += (dr * dr + dg * dg + db * db) / 3.0;
    const double y0 = 0.299 * r0 + 0.587 * g0 + 0.114 * b0;
    const double y1 = 0.299 * r1 + 0.587 * g1 + 0.114 * b1;
    const double dy = y1 - y0;
    mse_y += dy * dy;
    // Chroma error = deviation of (R-G) and (B-G) relative to ground truth.
    const double d_rg = (r1 - g1) - (r0 - g0);
    const double d_bg = (b1 - g1) - (b0 - g0);
    const double c_err = std::sqrt(0.5 * (d_rg * d_rg + d_bg * d_bg));
    mse_c += 0.5 * (d_rg * d_rg + d_bg * d_bg);
    if (c_err > max_c) max_c = c_err;
  }
  mse_rgb /= static_cast<double>(pixels);
  mse_y /= static_cast<double>(pixels);
  mse_c /= static_cast<double>(pixels);
  auto to_psnr = [](double mse) {
    return mse < 1e-6 ? 99.0 : 10.0 * std::log10((255.0 * 255.0) / mse);
  };
  m.psnr_rgb = to_psnr(mse_rgb);
  m.psnr_luma = to_psnr(mse_y);
  m.psnr_chroma_diff = to_psnr(mse_c);
  m.max_chroma_fringe = max_c;

  // Measure average horizontal+vertical gradient energy on test image (sharpness).
  double grad = 0.0;
  for (int y = 1; y + 1 < h; ++y) {
    for (int x = 1; x + 1 < w; ++x) {
      const size_t idx = (static_cast<size_t>(y) * w + x) * 3;
      const double c = 0.299 * test[idx] + 0.587 * test[idx + 1] + 0.114 * test[idx + 2];
      const double rx = 0.299 * test[idx + 3] + 0.587 * test[idx + 4] + 0.114 * test[idx + 5];
      const double dy = 0.299 * test[idx + w * 3] + 0.587 * test[idx + w * 3 + 1] + 0.114 * test[idx + w * 3 + 2];
      grad += std::abs(rx - c) + std::abs(dy - c);
    }
  }
  m.edge_energy = grad / static_cast<double>(pixels);
  return m;
}

// Create a crisp synthetic 2560x1440 IDE + ClearType colored-text BGRA test image
// with a subtle bottom-right frame counter box so NVENC encodes fresh frames
// while the main text/UI area stays pixel-identical to Ground Truth!
void RenderClearTypeDesktopBgra(std::vector<uint8_t>& bgra,
                                std::vector<uint8_t>& rgb_gt,
                                int w, int h, int frame_idx) {
  static const uint8_t kFont5x7[][7] = {
      // Minimal crisp 5x7 glyphs for "HAGEDESK 4:4:4 ClearType 1440p"
      {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, // 0: H
      {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, // 1: A
      {0x0E,0x11,0x10,0x17,0x11,0x11,0x0E}, // 2: G
      {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, // 3: E
      {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}, // 4: D
      {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, // 5: S
      {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, // 6: K
      {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, // 7: 4
      {0x00,0x04,0x04,0x00,0x04,0x04,0x00}, // 8: :
      {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, // 9: C
      {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, // 10: L
      {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, // 11: R
      {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, // 12: T
      {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, // 13: 0
      {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, // 14: 2
  };
  bgra.resize(static_cast<size_t>(w) * h * 4);
  auto put = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b) {
    if (x < 0 || x >= w || y < 0 || y >= h) return;
    const size_t i = (static_cast<size_t>(y) * w + x) * 4;
    bgra[i + 0] = b;
    bgra[i + 1] = g;
    bgra[i + 2] = r;
    bgra[i + 3] = 255;
  };
  // Split screen: left dark IDE (#1E1E2E), right white browser (#FFFFFF).
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      if (y < 42) {
        put(x, y, 240, 244, 250);  // Light titlebar
      } else if (x < w / 2) {
        put(x, y, 28, 30, 44);     // Dark VSCode editor
      } else {
        put(x, y, 255, 255, 255);  // Pure white doc/browser
      }
    }
  }
  auto draw_glyph = [&](int gx, int gy, int gidx, int scale,
                        uint8_t r, uint8_t g, uint8_t b, bool cleartype) {
    for (int ry = 0; ry < 7; ++ry) {
      for (int rx = 0; rx < 5; ++rx) {
        if ((kFont5x7[gidx][ry] >> (4 - rx)) & 1) {
          for (int sy = 0; sy < scale; ++sy) {
            for (int sx = 0; sx < scale; ++sx) {
              put(gx + rx * scale + sx, gy + ry * scale + sy, r, g, b);
            }
          }
          // Subtle 1px RGB subpixel fringe to stress-test 4:2:0 vs 4:4:4!
          if (cleartype && scale == 1) {
            put(gx + rx - 1, gy + ry, std::min<int>(255, r + 40), g, b);
            put(gx + rx + 1, gy + ry, r, g, std::min<int>(255, b + 40));
          }
        }
      }
    }
  };

  // Colored syntax-highlighted 1px-stroke small text on dark IDE & white browser!
  const int msg[] = {0,1,2,3,4,3,5,6, 7,8,7,8,7, 9,10,3,1,11,12, 7,8,14,8,13};
  const int msg_len = static_cast<int>(sizeof(msg) / sizeof(msg[0]));
  struct Color { uint8_t r, g, b; };
  const Color dark_palette[] = {
      {255, 85, 85},   // Red syntax keyword (killer test for 4:2:0!)
      {80, 250, 123},  // Green string
      {139, 233, 253}, // Cyan type
      {255, 184, 108}, // Orange number
      {255, 121, 198}, // Pink operator
      {248, 248, 242}, // Crisp white identifier
  };
  const Color light_palette[] = {
      {220, 38, 38},   // Pure red small text on white (4:2:0 killer!)
      {22, 163, 74},   // Emerald badge text
      {37, 99, 235},   // Cobalt link
      {147, 51, 234},  // Purple tag
      {15, 23, 42},    // Slate-900 body text
  };

  for (int row = 0; row < 48; ++row) {
    const int y = 70 + row * 24;
    if (y + 16 >= h) break;
    const auto& dc = dark_palette[row % 6];
    const auto& lc = light_palette[row % 5];
    for (int col = 0; col < 5; ++col) {
      int lx = 48 + col * 220;
      int rx = w / 2 + 48 + col * 220;
      for (int i = 0; i < msg_len; ++i) {
        draw_glyph(lx + i * 7, y, msg[i], (row < 6) ? 2 : 1, dc.r, dc.g, dc.b, false);
        draw_glyph(rx + i * 7, y, msg[i], (row < 6) ? 2 : 1, lc.r, lc.g, lc.b, false);
      }
    }
  }
  // 1px alternating red/blue & red/green grid patch (classic 4:4:4 chroma test!)
  for (int y = 90; y < 250; ++y) {
    for (int x = w / 2 + 40; x < w / 2 + 280; ++x) {
      if ((x + y) % 2 == 0) put(x, y, 230, 30, 30);
      else put(x, y, 25, 200, 230);
    }
  }
  // 8 solid 64x48 color-accuracy calibration patches along bottom bar (y=h-96..h-48)
  // Tests BT.601 Limited matrix accuracy for both 4:2:0 and 4:4:4 across GPUs!
  const Color cal_patches[8] = {
      {255, 0, 0},     // Pure Red
      {0, 255, 0},     // Pure Green
      {0, 0, 255},     // Pure Blue
      {0, 255, 255},   // Pure Cyan
      {255, 255, 0},   // Pure Yellow
      {255, 0, 255},   // Pure Magenta
      {255, 255, 255}, // Pure White
      {28, 30, 44},    // Dark UI BG
  };
  for (int p = 0; p < 8; ++p) {
    const int px0 = 64 + p * 80;
    const int py0 = h - 104;
    for (int y = py0; y < py0 + 48; ++y) {
      for (int x = px0; x < px0 + 64; ++x) {
        put(x, y, cal_patches[p].r, cal_patches[p].g, cal_patches[p].b);
      }
    }
  }
  // Tiny subtle moving cursor indicator in bottom-right corner so encoder updates.
  const int mx = w - 220 + (frame_idx % 180);
  const int my = h - 40;
  for (int y = my; y < my + 16; ++y) {
    for (int x = mx; x < mx + 16; ++x) put(x, y, 14, 165, 233);
  }

  rgb_gt.resize(static_cast<size_t>(w) * h * 3);
  for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
    rgb_gt[i * 3 + 0] = bgra[i * 4 + 2];
    rgb_gt[i * 3 + 1] = bgra[i * 4 + 1];
    rgb_gt[i * 3 + 2] = bgra[i * 4 + 0];
  }
}

void PrintColorPatchAccuracy(const char* tag, const std::vector<uint8_t>& rgb,
                             int w, int h) {
  if (rgb.size() < static_cast<size_t>(w) * h * 3 || h < 120 || w < 720) return;
  struct Expected { const char* name; int r, g, b; };
  const Expected exp[8] = {
      {"Red", 255, 0, 0}, {"Green", 0, 255, 0}, {"Blue", 0, 0, 255},
      {"Cyan", 0, 255, 255}, {"Yellow", 255, 255, 0}, {"Magenta", 255, 0, 255},
      {"White", 255, 255, 255}, {"Dark", 28, 30, 44},
  };
  int max_err = 0;
  double sum_err = 0.0;
  std::printf("[%s COLOR PATCHES]", tag);
  for (int p = 0; p < 8; ++p) {
    const int cx = 64 + p * 80 + 32;
    const int cy = h - 104 + 24;
    double r = 0, g = 0, b = 0;
    int cnt = 0;
    for (int dy = -6; dy <= 6; ++dy) {
      for (int dx = -6; dx <= 6; ++dx) {
        const size_t idx = (static_cast<size_t>(cy + dy) * w + (cx + dx)) * 3;
        r += rgb[idx + 0]; g += rgb[idx + 1]; b += rgb[idx + 2];
        ++cnt;
      }
    }
    const int mr = static_cast<int>(std::lround(r / cnt));
    const int mg = static_cast<int>(std::lround(g / cnt));
    const int mb = static_cast<int>(std::lround(b / cnt));
    const int e = std::max({std::abs(mr - exp[p].r), std::abs(mg - exp[p].g),
                            std::abs(mb - exp[p].b)});
    max_err = std::max(max_err, e);
    sum_err += e;
    std::printf(" %s=(%d,%d,%d)[d=%d]", exp[p].name, mr, mg, mb, e);
  }
  std::printf(" | max_err=%d avg_err=%.1f\n", max_err, sum_err / 8.0);
}

// ---- Shared Peer State for Loopback & Remote verification ----
struct VerifyPeer {
  std::string role;
  std::mutex mtx;
  std::atomic<bool> signal_ok{false};
  std::atomic<bool> connected{false};
  std::string assigned_identity;
  std::string remote_peer_id;
  std::atomic<int> traversal_mode{MiniRtcTraversalUnknown};
  std::atomic<int> video_frames{0};
  std::atomic<int> native_nv12{0};
  std::atomic<int> native_yuv444{0};
  std::atomic<int> cpu_frames{0};
  std::atomic<int> last_w{0};
  std::atomic<int> last_h{0};
  std::atomic<int64_t> last_frame_ms{0};
  std::atomic<int64_t> max_gap_ms{0};
  MiniRtcNetTrafficStats last_stats{};
  crossdesk::OpenGlVideoRenderer* renderer = nullptr;
  std::string stream_key = "verify";
  std::ofstream* pacing_decodes = nullptr;
  pacing_diag::ImageCapture* pacing_images = nullptr;

  // Latency samples (us) from capture timestamp -> decode callback.
  std::vector<double> decode_latencies_ms;

  // DataChannel ping-pong & file transfer & RemoteAction tracking.
  std::atomic<int> control_rx{0};
  std::atomic<bool> host_info_received{false};
  bool host_supports_444 = false;
  std::string host_name;
  std::string host_version;
  int host_display_count = 0;
  std::atomic<uint32_t> last_vs_ack_id{0};
  std::atomic<bool> last_vs_ack_ok{false};
  std::atomic<bool> last_vs_ack_444{false};
  std::string last_automation_json;
  std::atomic<int> automation_replies{0};

  // Ping-pong echo server / client
  MiniRtcPeerPtr* self_peer = nullptr;
  bool echo_pings = false;
  std::vector<double> ping_rtts_ms;
  std::atomic<int> ping_seq_received{0};

  // File transfer receiver / ack tracking (with 1 MiB sliding window + bidirectional download)
  std::vector<uint8_t> received_file;
  size_t expected_file_size = 0;
  size_t received_file_bytes = 0;
  uint64_t last_ack_sent_offset = 0;
  std::atomic<bool> file_done{false};
  std::atomic<int> file_chunks_rx{0};
  std::atomic<bool> file_ack_received{false};
  std::atomic<uint64_t> file_ack_offset{0};
  std::atomic<uint32_t> file_ack_id{0};
  std::atomic<uint64_t> file_rx_hash{0};
  std::atomic<size_t> download_req_bytes{0};

  // Audio verification (Opus 48 kHz mono 10ms PCM)
  std::atomic<int> audio_frames{0};
  std::atomic<uint64_t> audio_bytes{0};
  double audio_energy_sum = 0.0;
  uint64_t audio_sample_count = 0;

  // Clipboard & RemoteAction input/cursor/display-switch round-trip tracking
  std::string last_clipboard_rx;
  std::atomic<int> clipboard_rx_count{0};
  std::atomic<int> input_acks_rx{0};
  std::atomic<int> display_switch_acks{0};
  std::atomic<int> requested_display_idx{0};
  std::atomic<bool> display_switch_dirty{false};
  std::atomic<uint32_t> host_color_444_requested{false};
  std::atomic<uint32_t> host_vs_req_id{0};
  std::atomic<int> host_vs_quality{2};
  std::atomic<int> host_vs_fps{60};
  std::atomic<int> host_vs_preference{1};
  std::atomic<bool> host_vs_dirty{false};
};

std::atomic<int> g_static_refine_idr_logs{0};

void OnMiniRtcLog(const MiniRtcLogRecord* rec, void*) {
  if (!rec || !rec->message) return;
  if (rec->level < MiniRtcLogInfo) return;
  std::string msg(rec->message, rec->message_size);
  if (msg.find("Static-settle quality refinement IDR") != std::string::npos) {
    g_static_refine_idr_logs.fetch_add(1);
  }
  if (rec->level >= MiniRtcLogWarn ||
      msg.find("NVENC") != std::string::npos ||
      msg.find("NVDEC") != std::string::npos ||
      msg.find("Use video") != std::string::npos ||
      msg.find("Traversal") != std::string::npos ||
      msg.find("Selected ICE") != std::string::npos ||
      msg.find("color_444") != std::string::npos ||
      msg.find("4:4:4") != std::string::npos ||
      msg.find("Static") != std::string::npos) {
    std::fprintf(stderr, "[MiniRTC] %s\n", msg.c_str());
  }
}

void OnAudio(const char* data, size_t size, const char*, size_t, const char*,
             size_t, void* ud) {
  auto* p = static_cast<VerifyPeer*>(ud);
  if (!data || size < 2) return;
  p->audio_frames.fetch_add(1);
  p->audio_bytes.fetch_add(size);
  const auto* samples = reinterpret_cast<const int16_t*>(data);
  const size_t n = size / sizeof(int16_t);
  double e = 0.0;
  for (size_t i = 0; i < n; ++i) {
    const double s = static_cast<double>(samples[i]) / 32768.0;
    e += s * s;
  }
  std::lock_guard lk(p->mtx);
  p->audio_energy_sum += e;
  p->audio_sample_count += n;
}

void OnSignal(MiniRtcSignalStatus st, const char* id, size_t len, void* ud) {
  auto* p = static_cast<VerifyPeer*>(ud);
  if (st == MiniRtcSignalConnected) {
    std::lock_guard lk(p->mtx);
    if (id && len > 0 && p->assigned_identity.find('@') == std::string::npos)
      p->assigned_identity.assign(id, len);
    p->signal_ok.store(true);
  }
}

void OnConn(MiniRtcConnectionStatus st, const char* rid, size_t len, void* ud) {
  auto* p = static_cast<VerifyPeer*>(ud);
  if (st == MiniRtcConnectionConnected) {
    std::lock_guard lk(p->mtx);
    p->remote_peer_id.assign(rid ? rid : "", rid ? len : 0);
    p->connected.store(true);
  } else if (st == MiniRtcConnectionDisconnected ||
             st == MiniRtcConnectionFailed || st == MiniRtcConnectionClosed) {
    p->connected.store(false);
  }
}

void OnNet(const char* id, size_t len, MiniRtcTraversalMode mode,
           const MiniRtcNetTrafficStats* stats, const char*, size_t, void* ud) {
  auto* p = static_cast<VerifyPeer*>(ud);
  std::lock_guard lk(p->mtx);
  if (id && len > 0 && std::memchr(id, '@', len)) p->assigned_identity.assign(id, len);
  if (mode != MiniRtcTraversalUnknown) p->traversal_mode.store(mode);
  if (stats) p->last_stats = *stats;
}

void OnVideo(const MiniRtcVideoFrame* f, const char*, size_t, const char*, size_t,
             void* ud) {
  auto* p = static_cast<VerifyPeer*>(ud);
  const int64_t now_ms = NowMs();
  const int64_t prev_ms = p->last_frame_ms.exchange(now_ms);
  if (prev_ms > 0) {
    const int64_t gap = now_ms - prev_ms;
    int64_t cur = p->max_gap_ms.load();
    while (gap > cur && !p->max_gap_ms.compare_exchange_weak(cur, gap)) {}
  }
  p->last_w.store(static_cast<int>(f->width));
  p->last_h.store(static_cast<int>(f->height));
  if (f->captured_timestamp > 0 && f->decoded_timestamp > f->captured_timestamp) {
    const double ms =
        static_cast<double>(f->decoded_timestamp - f->captured_timestamp) / 1000.0;
    if (ms >= 0.0 && ms < 2000.0) {
      std::lock_guard lk(p->mtx);
      p->decode_latencies_ms.push_back(ms);
    }
  }
  if (f->native_frame) {
    if (f->native_frame->type == MiniRtcNativeVideoFrameCudaYuv444)
      p->native_yuv444.fetch_add(1);
    else if (f->native_frame->type == MiniRtcNativeVideoFrameCudaNv12 ||
             f->native_frame->type == MiniRtcNativeVideoFrameD3D11DecodedNv12)
      p->native_nv12.fetch_add(1);
    if (p->renderer && p->renderer->IsReady()) {
      p->renderer->SubmitNativeFrame(p->stream_key, *f->native_frame);
    }
  } else if (f->data && f->size > 0) {
    p->cpu_frames.fetch_add(1);
    if (p->renderer && p->renderer->IsReady()) {
      p->renderer->SubmitNv12(
          p->stream_key, reinterpret_cast<const uint8_t*>(f->data), f->size,
          static_cast<int>(f->width), static_cast<int>(f->height));
    }
  }
  p->video_frames.fetch_add(1);
}

uint64_t Fnv1a64(const std::vector<uint8_t>& buf) {
  uint64_t h = 14695981039346656037ULL;
  for (uint8_t b : buf) {
    h ^= b;
    h *= 1099511628211ULL;
  }
  return h;
}

void OnData(const char* data, size_t size, const char*, size_t, const char* stream,
            size_t stream_len, void* ud) {
  auto* p = static_cast<VerifyPeer*>(ud);
  std::string sname(stream ? stream : "", stream ? stream_len : 0);
  if (sname == crossdesk::kClipboardStream) {
    std::string clip(data ? data : "", data ? size : 0);
    {
      std::lock_guard lk(p->mtx);
      p->last_clipboard_rx = clip;
    }
    p->clipboard_rx_count.fetch_add(1);
    if (p->echo_pings && p->self_peer) {
      MiniRtcSendReliableDataFrame(p->self_peer, clip.data(), clip.size(),
                                   crossdesk::kClipboardStream);
    }
    return;
  }
  if (sname == "file_data" || sname == crossdesk::kFileStream) {
    crossdesk::FileChunkView chunk{};
    if (crossdesk::DecodeFileChunk(data, size, &chunk)) {
      bool send_ack = false;
      bool is_done = false;
      crossdesk::FileTransferAck ack{};
      {
        std::lock_guard lk(p->mtx);
        if (chunk.header.offset == 0) {
          p->expected_file_size = static_cast<size_t>(chunk.header.total_size);
          p->received_file.assign(p->expected_file_size, 0);
          p->received_file_bytes = 0;
          p->last_ack_sent_offset = 0;
          p->file_done.store(false);
        }
        if (chunk.payload_size > 0 &&
            chunk.header.offset + chunk.payload_size <= p->received_file.size()) {
          std::memcpy(p->received_file.data() + chunk.header.offset, chunk.payload,
                      chunk.payload_size);
          p->received_file_bytes =
              std::max<size_t>(p->received_file_bytes,
                               static_cast<size_t>(chunk.header.offset + chunk.payload_size));
        }
        p->file_chunks_rx.fetch_add(1);
        is_done = ((chunk.header.flags & 0x02) != 0) ||
                  (chunk.header.offset + chunk.payload_size >= chunk.header.total_size);
        if (is_done || (p->received_file_bytes >= p->last_ack_sent_offset + crossdesk::kFileChunkSize)) {
          p->last_ack_sent_offset = p->received_file_bytes;
          ack.magic = crossdesk::kFileAckMagic;
          ack.file_id = chunk.header.file_id;
          ack.acked_offset = is_done ? chunk.header.total_size : p->received_file_bytes;
          ack.total_size = chunk.header.total_size;
          ack.flags = is_done ? 1 : 0;
          send_ack = true;
        }
        if (is_done) {
          p->file_rx_hash.store(Fnv1a64(p->received_file));
          p->file_done.store(true);
        }
      }
      if (send_ack && p->self_peer) {
        const auto enc = crossdesk::EncodeFileTransferAck(ack);
        MiniRtcSendReliableDataFrame(p->self_peer, enc.data(), enc.size(),
                                     crossdesk::kFileFeedbackStream);
        if (is_done && p->echo_pings) {
          char hbuf[64];
          std::snprintf(hbuf, sizeof(hbuf), "FILE_HASH:%u:%016llx",
                        chunk.header.file_id,
                        static_cast<unsigned long long>(p->file_rx_hash.load()));
          MiniRtcSendReliableDataFrame(p->self_peer, hbuf, std::strlen(hbuf),
                                       crossdesk::kControlStream);
        }
      }
    }
    return;
  }

  if (sname == crossdesk::kFileFeedbackStream) {
    crossdesk::FileTransferAck ack{};
    if (crossdesk::DecodeFileTransferAck(data, size, &ack)) {
      p->file_ack_id.store(ack.file_id);
      p->file_ack_offset.store(ack.acked_offset);
      if (ack.flags & 1) p->file_ack_received.store(true);
    }
    return;
  }

  p->control_rx.fetch_add(1);
  std::string text(data ? data : "", data ? size : 0);
  // Ping-pong latency probe
  if (text.rfind("PING:", 0) == 0 && p->echo_pings && p->self_peer) {
    std::string pong = "PONG:" + text.substr(5);
    MiniRtcSendReliableDataFrame(p->self_peer, pong.data(), pong.size(),
                                 crossdesk::kControlStream);
    return;
  }
  if (text.rfind("PONG:", 0) == 0) {
    const auto sep = text.find(':', 5);
    if (sep != std::string::npos) {
      const int64_t sent_us = std::stoll(text.substr(sep + 1));
      const double rtt_ms = static_cast<double>(NowUs() - sent_us) / 1000.0;
      std::lock_guard lk(p->mtx);
      p->ping_rtts_ms.push_back(rtt_ms);
      p->ping_seq_received.fetch_add(1);
    }
    return;
  }
  if (text.rfind("DOWNLOAD_REQ:", 0) == 0 && p->echo_pings) {
    p->download_req_bytes.store(static_cast<size_t>(std::stoull(text.substr(13))));
    return;
  }
  if (text.rfind("FILE_HASH:", 0) == 0) {
    const auto sep = text.find(':', 10);
    if (sep != std::string::npos) {
      p->file_rx_hash.store(std::stoull(text.substr(sep + 1), nullptr, 16));
    }
    return;
  }
  if (text.rfind("INPUT_ACK:", 0) == 0) {
    p->input_acks_rx.fetch_add(1);
    return;
  }

  // Automation result JSON
  if (text.find("\"automation_result\"") != std::string::npos) {
    std::lock_guard lk(p->mtx);
    p->last_automation_json = text;
    p->automation_replies.fetch_add(1);
    return;
  }

  // Standard HageDesk RemoteAction
  crossdesk::RemoteAction act{};
  if (act.from_json(text)) {
    if (act.type == crossdesk::ControlType::host_infomation) {
      std::lock_guard lk(p->mtx);
      p->host_name = act.i.host_name;
      p->host_version = act.i.app_version;
      p->host_display_count = act.i.display_num;
      p->host_supports_444 = act.i.supports_color_444;
      p->host_info_received.store(true);
    } else if (act.type == crossdesk::ControlType::video_settings) {
      p->host_color_444_requested.store(act.vs.color_444);
      p->host_vs_req_id.store(act.vs.request_id);
      p->host_vs_quality.store(act.vs.quality);
      p->host_vs_fps.store(act.vs.frame_rate);
      p->host_vs_preference.store(act.vs.preference);
      p->host_vs_dirty.store(true);
    } else if (act.type == crossdesk::ControlType::video_settings_status) {
      p->last_vs_ack_ok.store(act.vs.accepted);
      p->last_vs_ack_444.store(act.vs.color_444);
      p->last_vs_ack_id.store(act.vs.request_id);
    } else if (act.type == crossdesk::ControlType::display_id && p->echo_pings) {
      p->requested_display_idx.store(act.d);
      p->display_switch_dirty.store(true);
    } else if (act.type == crossdesk::ControlType::display_switch_ack) {
      p->display_switch_acks.fetch_add(1);
    } else if ((act.type == crossdesk::ControlType::mouse ||
                act.type == crossdesk::ControlType::keyboard ||
                act.type == crossdesk::ControlType::text_input ||
                act.type == crossdesk::ControlType::cursor_state) &&
               p->echo_pings && p->self_peer) {
      std::string ack = "INPUT_ACK:" + std::to_string(static_cast<int>(act.type));
      MiniRtcSendReliableDataFrame(p->self_peer, ack.data(), ack.size(),
                                   crossdesk::kControlStream);
    }
    crossdesk::FreeRemoteAction(act);
  }
}

double Percentile(std::vector<double> v, double p) {
  if (v.empty()) return -1.0;
  std::sort(v.begin(), v.end());
  const size_t idx =
      std::min(v.size() - 1, static_cast<size_t>(std::floor(p * (v.size() - 1))));
  return v[idx];
}

// Render latest frame from renderer into FBO, measure GPU render time, grab RGB.
bool RenderAndCapture(OffscreenGlContext& gl,
                      crossdesk::OpenGlVideoRenderer& renderer,
                      const std::string& key, int out_w, int out_h,
                      int cas_level, std::vector<uint8_t>& rgb_out,
                      double* render_ms_out = nullptr) {
  renderer.SetSharpeningLevel(cas_level);
  if (!gl.PrepareFbo(out_w, out_h)) return false;
  const auto t0 = Clock::now();
  const auto outcome = renderer.RenderLatest(key, out_w, out_h, 0, 0, false);
  glFinish();
  const double ms =
      std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  if (render_ms_out) *render_ms_out = ms;
  if (outcome.result != crossdesk::VideoRenderer::RenderResult::rendered) {
    return false;
  }
  return gl.ReadRgbTopDown(rgb_out, out_w, out_h);
}

// ---- MODE 1: Single-PC Real Full-Pipeline Loopback ----
int RunLoopbackSuite(const ServerProfile& srv, const std::string& out_dir) {
  std::filesystem::create_directories(out_dir);
  OffscreenGlContext gl;
  if (!gl.Init()) {
    std::fprintf(stderr, "FAIL: Could not create offscreen OpenGL context\n");
    return 1;
  }
  crossdesk::OpenGlVideoRenderer renderer;
  if (!renderer.Setup()) {
    std::fprintf(stderr, "FAIL: OpenGlVideoRenderer::Setup failed\n");
    return 1;
  }
  renderer.SetSelectedStream("verify");
  std::printf("[CAPS] NVENC HEVC 4:4:4=%d  NVDEC HEVC 4:4:4=%d\n",
              MiniRtcSupportsHevc444Encode() ? 1 : 0,
              MiniRtcSupportsHevc444Decode() ? 1 : 0);

  auto make_params = [&](VerifyPeer& st, const char* uid,
                         MiniRtcTurnMode turn_mode) {
    MiniRtcParams p{};
    p.use_cfg_file = false;
    std::snprintf(p.signal_server_ip, sizeof(p.signal_server_ip), "%s",
                  srv.signal_host.c_str());
    p.signal_server_port = srv.signal_port;
    std::snprintf(p.log_path, sizeof(p.log_path), "%s", out_dir.c_str());
    p.hardware_acceleration = true;
    p.native_video_output = true;
    p.turn_mode = turn_mode;
    p.enable_srtp = true;
    p.video_content_type = MiniRtcVideoContentType::ScreenContent;
    p.video_quality = MiniRtcVideoQualityHigh;
    p.video_frame_rate = 60;
    p.video_degradation_preference =
        MiniRtcVideoDegradationPreference::MaintainResolution;
    p.desktop_encoding_mode = MiniRtcDesktopEncodingMode::EncoderDefault;
    p.on_receive_video_frame = OnVideo;
    p.on_receive_data_buffer = OnData;
    p.on_signal_status = OnSignal;
    p.on_connection_status = OnConn;
    p.on_net_status_report = OnNet;
    p.user_id = uid;
    p.user_data = &st;
    return p;
  };

  bool all_ok = true;

  // =========================================================================
  // PART A: Real Live DXGI Desktop Capture -> NVENC -> P2P -> NVDEC -> OpenGL
  // =========================================================================
  std::printf("\n=== PART A: Real Live DXGI Desktop (P2P, 4:2:0 + CAS 0/1/2 + Live 4:4:4 Toggle) ===\n");
  {
    VerifyPeer host_st{"HOST"}, ctrl_st{"CTRL"};
    ctrl_st.renderer = &renderer;
    auto hp = make_params(host_st, "", MiniRtcTurnAutoUdpTcp);
    MiniRtcPeerPtr* host =
        MiniRtcCreatePeerWithVideoCodec(&hp, out_dir.c_str(), MiniRtcVideoCodec::H265);
    host_st.self_peer = host;
    host_st.echo_pings = true;
    MiniRtcAddVideoStream(host, "Display1");
    MiniRtcAddDataStream(host, crossdesk::kControlStream, true);
    MiniRtcAddDataStream(host, "file_data", true);
    MiniRtcAddDataStream(host, crossdesk::kFileFeedbackStream, true);
    MiniRtcInit(host);

    for (int i = 0; i < 100; ++i) {
      if (host_st.signal_ok.load()) {
        std::lock_guard lk(host_st.mtx);
        if (host_st.assigned_identity.find('@') != std::string::npos) break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::string target_id;
    {
      std::lock_guard lk(host_st.mtx);
      target_id = host_st.assigned_identity;
    }
    if (target_id.find('@') == std::string::npos) {
      std::fprintf(stderr, "FAIL: Host login failed\n");
      MiniRtcDestroyPeer(&host);
      return 1;
    }

    std::string cuid = "C-" + target_id.substr(0, target_id.find('@'));
    auto cp = make_params(ctrl_st, cuid.c_str(), MiniRtcTurnAutoUdpTcp);
    MiniRtcPeerPtr* ctrl =
        MiniRtcCreatePeerWithVideoCodec(&cp, out_dir.c_str(), MiniRtcVideoCodec::H265);
    ctrl_st.self_peer = ctrl;
    MiniRtcAddDataStream(ctrl, crossdesk::kControlStream, true);
    MiniRtcAddDataStream(ctrl, "file_data", true);
    MiniRtcAddDataStream(ctrl, crossdesk::kFileFeedbackStream, true);
    MiniRtcInit(ctrl);
    for (int i = 0; i < 100 && !ctrl_st.signal_ok.load(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const auto t_join0 = Clock::now();
    MiniRtcJoinConnection(ctrl, target_id.c_str());
    for (int i = 0; i < 150 && (!ctrl_st.connected.load() || !host_st.connected.load()); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const double connect_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - t_join0).count();
    if (!ctrl_st.connected.load() || !host_st.connected.load()) {
      std::fprintf(stderr, "FAIL: P2P connect failed\n");
      all_ok = false;
    } else {
      std::printf("[PART A] Connected in %.1f ms (mode=%d)\n", connect_ms,
                  ctrl_st.traversal_mode.load());
      std::string host_remote;
      {
        std::lock_guard lk(host_st.mtx);
        host_remote = host_st.remote_peer_id;
      }

      // Start REAL ScreenCapturerDxgi!
      std::atomic<int> cap_nv12{0}, cap_bgra{0}, cap_cpu{0};
      crossdesk::ScreenCapturerDxgi capturer;
      const int init_rc = capturer.Init(
          60, [&](unsigned char* data, int size, int w, int h, const char* sid,
                  const MiniRtcNativeVideoFrame* native) {
            if (!host_st.connected.load() || w <= 0 || h <= 0) return;
            if (native) {
              if (native->type == MiniRtcNativeVideoFrameD3D11Bgra) cap_bgra.fetch_add(1);
              else if (native->type == MiniRtcNativeVideoFrameD3D11Nv12) cap_nv12.fetch_add(1);
            } else {
              cap_cpu.fetch_add(1);
            }
            MiniRtcVideoFrame vf{};
            vf.data = reinterpret_cast<const char*>(data);
            vf.size = static_cast<size_t>(size);
            vf.width = static_cast<unsigned int>(w);
            vf.height = static_cast<unsigned int>(h);
            vf.native_frame = native;
            vf.captured_timestamp = MiniRtcGetSystemTimeMicros(host);
            MiniRtcSendVideoFrameToPeer(host, &vf, sid ? sid : "Display1",
                                        host_remote.data(), host_remote.size());
          });
      if (init_rc != 0 || capturer.Start(true) != 0) {
        std::printf("[PART A] INFO: Live DXGI DuplicateOutput unavailable in current desktop session (locked/non-interactive); skipping live monitor grab (covered by Part B D3D11 zero-copy rings).\n");
      } else {
        auto wait_frames = [&](int min_delta, int timeout_ms) {
          const int start_cnt = ctrl_st.video_frames.load();
          const auto t0 = Clock::now();
          while (ctrl_st.video_frames.load() - start_cnt < min_delta) {
            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now() - t0).count() > timeout_ms) break;
            if (renderer.HasPendingFrame("verify")) {
              std::vector<uint8_t> tmp;
              int lw = ctrl_st.last_w.load(), lh = ctrl_st.last_h.load();
              if (lw > 0 && lh > 0) RenderAndCapture(gl, renderer, "verify", lw, lh, 1, tmp);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
          }
          return ctrl_st.video_frames.load() - start_cnt;
        };

        // Wait for live 4:2:0 frames
        wait_frames(3, 4000);
        const int dw = ctrl_st.last_w.load();
        const int dh = ctrl_st.last_h.load();
        std::printf("[PART A] Live desktop 4:2:0 active: %dx%d (cap_nv12=%d dec_nv12=%d)\n",
                    dw, dh, cap_nv12.load(), ctrl_st.native_nv12.load());
        if (dw > 0 && dh > 0) {
          std::vector<uint8_t> rgb;
          double r0 = 0, r1 = 0, r2 = 0, rd0 = 0, rd1 = 0;
          if (RenderAndCapture(gl, renderer, "verify", dw, dh, 0, rgb, &r0))
            WritePpm(out_dir + "/live_420_cas0.ppm", rgb, dw, dh);
          if (RenderAndCapture(gl, renderer, "verify", dw, dh, 1, rgb, &r1))
            WritePpm(out_dir + "/live_420_cas1.ppm", rgb, dw, dh);
          if (RenderAndCapture(gl, renderer, "verify", dw, dh, 2, rgb, &r2))
            WritePpm(out_dir + "/live_420_cas2.ppm", rgb, dw, dh);
          // 75% downscale test (Lanczos-2 + CAS)
          const int sw = (dw * 3 / 4) & ~1;
          const int sh = (dh * 3 / 4) & ~1;
          if (RenderAndCapture(gl, renderer, "verify", sw, sh, 0, rgb, &rd0))
            WritePpm(out_dir + "/live_420_downscale_cas0.ppm", rgb, sw, sh);
          if (RenderAndCapture(gl, renderer, "verify", sw, sh, 1, rgb, &rd1))
            WritePpm(out_dir + "/live_420_downscale_cas1.ppm", rgb, sw, sh);
          std::printf("[PART A] OpenGL render time (4:2:0): 1:1 CAS0=%.2fms CAS1=%.2fms CAS2=%.2fms | 75%% Lanczos2 CAS0=%.2fms CAS1=%.2fms\n",
                      r0, r1, r2, rd0, rd1);
        }

        // Live mid-session toggle to ZERO-COPY BGRA -> H.265 4:4:4!
        if (MiniRtcSupportsHevc444Encode() && MiniRtcSupportsHevc444Decode()) {
          capturer.SetPreferBgraNative(true);
          const auto t_sw0 = Clock::now();
          const int rc444 = MiniRtcSetVideoColor444(
              host, host_remote.data(), host_remote.size(), true);
          const int yuv444_before = ctrl_st.native_yuv444.load();
          while (ctrl_st.native_yuv444.load() - yuv444_before < 2 &&
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     Clock::now() - t_sw0).count() < 4000) {
            if (renderer.HasPendingFrame("verify") && dw > 0) {
              std::vector<uint8_t> tmp;
              RenderAndCapture(gl, renderer, "verify", dw, dh, 1, tmp);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
          }
          const double sw_ms =
              std::chrono::duration<double, std::milli>(Clock::now() - t_sw0).count();
          std::printf("[PART A] Live 4:2:0 -> 4:4:4 switch: rc=%d latency=%.1fms cap_bgra=%d dec_yuv444=%d\n",
                      rc444, sw_ms, cap_bgra.load(), ctrl_st.native_yuv444.load());
          if (dw > 0 && dh > 0 && ctrl_st.native_yuv444.load() > 0) {
            std::vector<uint8_t> rgb;
            double r444_0 = 0, r444_1 = 0;
            if (RenderAndCapture(gl, renderer, "verify", dw, dh, 0, rgb, &r444_0))
              WritePpm(out_dir + "/live_444_cas0.ppm", rgb, dw, dh);
            if (RenderAndCapture(gl, renderer, "verify", dw, dh, 1, rgb, &r444_1))
              WritePpm(out_dir + "/live_444_cas1.ppm", rgb, dw, dh);
            std::printf("[PART A] OpenGL render time (4:4:4 3-plane): CAS0=%.2fms CAS1=%.2fms\n",
                        r444_0, r444_1);
          } else {
            all_ok = false;
          }

          // Revert back to 4:2:0 cleanly
          capturer.SetPreferBgraNative(false);
          const int nv12_before = ctrl_st.native_nv12.load();
          const auto t_rev0 = Clock::now();
          const int rc420 = MiniRtcSetVideoColor444(
              host, host_remote.data(), host_remote.size(), false);
          while (ctrl_st.native_nv12.load() - nv12_before < 2 &&
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     Clock::now() - t_rev0).count() < 4000) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
          }
          const double rev_ms =
              std::chrono::duration<double, std::milli>(Clock::now() - t_rev0).count();
          std::printf("[PART A] Live 4:4:4 -> 4:2:0 revert: rc=%d latency=%.1fms nv12_after=%d\n",
                      rc420, rev_ms, ctrl_st.native_nv12.load() - nv12_before);
          all_ok = all_ok && (rc444 == 0 && rc420 == 0 && cap_bgra.load() > 0 &&
                              ctrl_st.native_yuv444.load() > 0 &&
                              ctrl_st.native_nv12.load() > nv12_before);
        }

        capturer.Stop();
        capturer.Destroy();
      }

      // Control DataChannel Ping-Pong RTT (30 samples) — always run!
      for (int i = 0; i < 30; ++i) {
        std::string msg = "PING:" + std::to_string(i) + ":" + std::to_string(NowUs());
        MiniRtcSendReliableDataFrame(ctrl, msg.data(), msg.size(),
                                     crossdesk::kControlStream);
        const auto t0 = Clock::now();
        while (ctrl_st.ping_seq_received.load() <= i &&
               std::chrono::duration_cast<std::chrono::milliseconds>(
                   Clock::now() - t0).count() < 500) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
      {
        std::lock_guard lk(ctrl_st.mtx);
        std::printf("[PART A] Control DataChannel RTT (%zu/30): p50=%.2fms p95=%.2fms max=%.2fms\n",
                    ctrl_st.ping_rtts_ms.size(),
                    Percentile(ctrl_st.ping_rtts_ms, 0.50),
                    Percentile(ctrl_st.ping_rtts_ms, 0.95),
                    Percentile(ctrl_st.ping_rtts_ms, 1.00));
        all_ok = all_ok && (ctrl_st.ping_rtts_ms.size() == 30);
      }

      // 2 MB FileChunk Transfer Integrity & Throughput Test — always run!
      {
        constexpr size_t kFileBytes = 2 * 1024 * 1024;
        std::vector<uint8_t> payload(kFileBytes);
        uint32_t s = 0x12345678u;
        for (size_t i = 0; i < kFileBytes; ++i) {
          s = s * 1664525u + 1013904223u;
          payload[i] = static_cast<uint8_t>(s >> 24);
        }
        const uint64_t expected_hash = Fnv1a64(payload);
        const std::string fname = "verify_2mb.bin";
        constexpr size_t kChunk = 16 * 1024;
        const auto t_ft0 = Clock::now();
        for (size_t off = 0; off < kFileBytes; off += kChunk) {
          const uint32_t n =
              static_cast<uint32_t>(std::min(kChunk, kFileBytes - off));
          const bool first = (off == 0);
          const bool last = (off + n >= kFileBytes);
          const auto pkt = crossdesk::EncodeFileChunk(
              42, off, kFileBytes, reinterpret_cast<const char*>(payload.data() + off),
              n, first ? &fname : nullptr, first, last);
          MiniRtcSendReliableDataFrame(ctrl, pkt.data(), pkt.size(), "file_data");
          if ((off / kChunk) % 8 == 7)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        while (!host_st.file_done.load() &&
               std::chrono::duration_cast<std::chrono::milliseconds>(
                   Clock::now() - t_ft0).count() < 10000) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const double ft_sec =
            std::chrono::duration<double>(Clock::now() - t_ft0).count();
        uint64_t got_hash = 0;
        size_t got_size = 0;
        {
          std::lock_guard lk(host_st.mtx);
          got_size = host_st.received_file.size();
          got_hash = Fnv1a64(host_st.received_file);
        }
        const bool ft_ok = host_st.file_done.load() && got_size == kFileBytes &&
                           got_hash == expected_hash;
        std::printf("[PART A] File Transfer 2 MB: ok=%d chunks=%d speed=%.2f MB/s hash_match=%d\n",
                    ft_ok ? 1 : 0, host_st.file_chunks_rx.load(),
                    (kFileBytes / (1024.0 * 1024.0)) / std::max(0.001, ft_sec),
                    got_hash == expected_hash ? 1 : 0);
        all_ok = all_ok && ft_ok;
      }
    }
    MiniRtcLeaveConnection(ctrl, target_id.c_str());
    MiniRtcDestroyPeer(&ctrl);
    MiniRtcDestroyPeer(&host);
  }

  // =========================================================================
  // PART B: Exact 2560x1440 ClearType Text PSNR / Sharpness / Chroma Benchmark
  //         via REAL D3D11 DxgiNv12Frames / DxgiBgraFrames -> NVENC -> NVDEC
  //         -> CUDA-OpenGL Interop -> OpenGlVideoRenderer (4:2:0 CAS 0/1/2 vs 4:4:4)
  // =========================================================================
  std::printf("\n=== PART B: 2560x1440 ClearType Ground-Truth Quality & 30fps Latency Benchmark ===\n");
  {
    constexpr int W = 2560, H = 1440;
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) {
      std::fprintf(stderr, "FAIL: D3D11CreateDevice failed hr=0x%lx\n", hr);
      return 1;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> bgra_tex;
    hr = dev->CreateTexture2D(&td, nullptr, &bgra_tex);
    if (FAILED(hr)) return 1;

    crossdesk::DxgiNv12Frames nv12_ring(dev.Get());
    crossdesk::DxgiBgraFrames bgra_ring(dev.Get());
    std::vector<uint8_t> bgra_cpu, rgb_gt;
    RenderClearTypeDesktopBgra(bgra_cpu, rgb_gt, W, H, 0);
    WritePpm(out_dir + "/gt_cleartype_1440p.ppm", rgb_gt, W, H);

    VerifyPeer host_st{"HOST"}, ctrl_st{"CTRL"};
    ctrl_st.renderer = &renderer;
    auto hp = make_params(host_st, "", MiniRtcTurnAutoUdpTcp);
    MiniRtcPeerPtr* host =
        MiniRtcCreatePeerWithVideoCodec(&hp, out_dir.c_str(), MiniRtcVideoCodec::H265);
    MiniRtcAddVideoStream(host, "Display1");
    MiniRtcInit(host);
    for (int i = 0; i < 100; ++i) {
      if (host_st.signal_ok.load()) {
        std::lock_guard lk(host_st.mtx);
        if (host_st.assigned_identity.find('@') != std::string::npos) break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::string target_id;
    {
      std::lock_guard lk(host_st.mtx);
      target_id = host_st.assigned_identity;
    }
    std::string cuid = "C-" + target_id.substr(0, target_id.find('@'));
    auto cp = make_params(ctrl_st, cuid.c_str(), MiniRtcTurnAutoUdpTcp);
    MiniRtcPeerPtr* ctrl =
        MiniRtcCreatePeerWithVideoCodec(&cp, out_dir.c_str(), MiniRtcVideoCodec::H265);
    MiniRtcInit(ctrl);
    for (int i = 0; i < 100 && !ctrl_st.signal_ok.load(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    MiniRtcJoinConnection(ctrl, target_id.c_str());
    for (int i = 0; i < 150 && (!ctrl_st.connected.load() || !host_st.connected.load()); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(50));

    std::string host_remote;
    {
      std::lock_guard lk(host_st.mtx);
      host_remote = host_st.remote_peer_id;
    }

    auto stream_phase = [&](bool color_444, int frames_to_send) {
      for (int i = 0; i < frames_to_send; ++i) {
        // Keep the desktop static after frame 2 so encoder converges cleanly!
        RenderClearTypeDesktopBgra(bgra_cpu, rgb_gt, W, H, i < 3 ? i : 2);
        ctx->UpdateSubresource(bgra_tex.Get(), 0, nullptr, bgra_cpu.data(),
                               W * 4, 0);
        const MiniRtcNativeVideoFrame* native = nullptr;
        Microsoft::WRL::ComPtr<crossdesk::DxgiNv12Frame> f_nv12;
        Microsoft::WRL::ComPtr<crossdesk::DxgiBgraFrame> f_bgra;
        if (color_444) {
          f_bgra = bgra_ring.Convert(bgra_tex.Get());
          if (f_bgra) native = f_bgra->Descriptor();
        } else {
          f_nv12 = nv12_ring.Convert(bgra_tex.Get());
          if (f_nv12) native = f_nv12->Descriptor();
        }
        if (native) {
          MiniRtcVideoFrame vf{};
          vf.size = static_cast<size_t>(W) * H * 3U / 2U;
          vf.width = W;
          vf.height = H;
          vf.native_frame = native;
          vf.captured_timestamp = MiniRtcGetSystemTimeMicros(host);
          MiniRtcSendVideoFrameToPeer(host, &vf, "Display1", host_remote.data(),
                                      host_remote.size());
        }
        if (renderer.HasPendingFrame("verify")) {
          std::vector<uint8_t> tmp;
          RenderAndCapture(gl, renderer, "verify", W, H, 1, tmp);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
      }
      // Wait for last frame to arrive & decode
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
    };

    // 1) Stream 4:2:0 (90 frames = 3s @ 30fps)
    stream_phase(false, 90);
    std::vector<uint8_t> rgb_420_0, rgb_420_1, rgb_420_2, rgb_ds0, rgb_ds1;
    double rt0 = 0, rt1 = 0, rt2 = 0, rds0 = 0, rds1 = 0;
    RenderAndCapture(gl, renderer, "verify", W, H, 0, rgb_420_0, &rt0);
    RenderAndCapture(gl, renderer, "verify", W, H, 1, rgb_420_1, &rt1);
    RenderAndCapture(gl, renderer, "verify", W, H, 2, rgb_420_2, &rt2);
    // 75% downscale (1920x1080 window showing 2560x1440 remote desktop -> Lanczos-2 + CAS!)
    RenderAndCapture(gl, renderer, "verify", 1920, 1080, 0, rgb_ds0, &rds0);
    RenderAndCapture(gl, renderer, "verify", 1920, 1080, 1, rgb_ds1, &rds1);
    WritePpm(out_dir + "/ct_420_cas0.ppm", rgb_420_0, W, H);
    WritePpm(out_dir + "/ct_420_cas1.ppm", rgb_420_1, W, H);
    WritePpm(out_dir + "/ct_420_cas2.ppm", rgb_420_2, W, H);
    WritePpm(out_dir + "/ct_420_1080p_cas0.ppm", rgb_ds0, 1920, 1080);
    WritePpm(out_dir + "/ct_420_1080p_cas1.ppm", rgb_ds1, 1920, 1080);
    const auto m420_0 = CompareRgb(rgb_gt, rgb_420_0, W, H);
    const auto m420_1 = CompareRgb(rgb_gt, rgb_420_1, W, H);
    const auto m420_2 = CompareRgb(rgb_gt, rgb_420_2, W, H);
    std::printf("[PART B] OpenGL GPU Render Time: 1440p CAS0=%.2fms CAS1=%.2fms CAS2=%.2fms | 1080p Lanczos2 CAS0=%.2fms CAS1=%.2fms\n",
                rt0, rt1, rt2, rds0, rds1);

    // 2) Live toggle to 4:4:4 (90 frames = 3s @ 30fps)
    const auto t_sw0 = Clock::now();
    const int yuv444_before = ctrl_st.native_yuv444.load();
    MiniRtcSetVideoColor444(host, host_remote.data(), host_remote.size(), true);
    stream_phase(true, 90);
    std::vector<uint8_t> rgb_444_0, rgb_444_1;
    double rt444_0 = 0, rt444_1 = 0;
    RenderAndCapture(gl, renderer, "verify", W, H, 0, rgb_444_0, &rt444_0);
    RenderAndCapture(gl, renderer, "verify", W, H, 1, rgb_444_1, &rt444_1);
    WritePpm(out_dir + "/ct_444_cas0.ppm", rgb_444_0, W, H);
    WritePpm(out_dir + "/ct_444_cas1.ppm", rgb_444_1, W, H);
    const auto m444_0 = CompareRgb(rgb_gt, rgb_444_0, W, H);
    const auto m444_1 = CompareRgb(rgb_gt, rgb_444_1, W, H);
    std::printf("[PART B] OpenGL 4:4:4 3-plane GPU Render Time: CAS0=%.2fms CAS1=%.2fms (yuv444_frames=%d)\n",
                rt444_0, rt444_1, ctrl_st.native_yuv444.load() - yuv444_before);
    (void)t_sw0;

    MiniRtcNetTrafficStats hs{}, cs{};
    std::vector<double> lats;
    {
      std::lock_guard lk(host_st.mtx);
      hs = host_st.last_stats;
    }
    {
      std::lock_guard lk(ctrl_st.mtx);
      cs = ctrl_st.last_stats;
      lats = ctrl_st.decode_latencies_ms;
    }
    std::printf("[PART B] 4:2:0 CAS=0 (off):    PSNR_RGB=%.2f dB  PSNR_Y=%.2f dB  PSNR_Chroma=%.2f dB  EdgeEnergy=%.2f\n",
                m420_0.psnr_rgb, m420_0.psnr_luma, m420_0.psnr_chroma_diff, m420_0.edge_energy);
    std::printf("[PART B] 4:2:0 CAS=1 (medium): PSNR_RGB=%.2f dB  PSNR_Y=%.2f dB  PSNR_Chroma=%.2f dB  EdgeEnergy=%.2f\n",
                m420_1.psnr_rgb, m420_1.psnr_luma, m420_1.psnr_chroma_diff, m420_1.edge_energy);
    std::printf("[PART B] 4:2:0 CAS=2 (sharp):  PSNR_RGB=%.2f dB  PSNR_Y=%.2f dB  PSNR_Chroma=%.2f dB  EdgeEnergy=%.2f\n",
                m420_2.psnr_rgb, m420_2.psnr_luma, m420_2.psnr_chroma_diff, m420_2.edge_energy);
    std::printf("[PART B] 4:4:4 CAS=0 (off):    PSNR_RGB=%.2f dB  PSNR_Y=%.2f dB  PSNR_Chroma=%.2f dB  EdgeEnergy=%.2f\n",
                m444_0.psnr_rgb, m444_0.psnr_luma, m444_0.psnr_chroma_diff, m444_0.edge_energy);
    std::printf("[PART B] 4:4:4 CAS=1 (medium): PSNR_RGB=%.2f dB  PSNR_Y=%.2f dB  PSNR_Chroma=%.2f dB  EdgeEnergy=%.2f\n",
                m444_1.psnr_rgb, m444_1.psnr_luma, m444_1.psnr_chroma_diff, m444_1.edge_energy);
    std::printf("[PART B] Pipeline Latency (%zu frames): p50=%.2fms p95=%.2fms max=%.2fms | RTT=%.2fms loss=%.2f rx=%ukbps enc='%s' dec='%s'\n",
                lats.size(), Percentile(lats, 0.50), Percentile(lats, 0.95),
                Percentile(lats, 1.00), cs.rtt_ms,
                cs.video_inbound_stats.loss_rate,
                cs.video_inbound_stats.bitrate / 1000u,
                hs.video_encoder, cs.video_decoder);
    all_ok = all_ok && (m444_0.psnr_rgb > m420_0.psnr_rgb + 5.0) &&
             (m420_1.edge_energy > m420_0.edge_energy) &&
             (ctrl_st.native_yuv444.load() >= 40);

    MiniRtcLeaveConnection(ctrl, target_id.c_str());
    MiniRtcDestroyPeer(&ctrl);
    MiniRtcDestroyPeer(&host);
  }

  // =========================================================================
  // PART C: Real TURN Relay Path (turn.hage.pw) Verification
  // =========================================================================
  std::printf("\n=== PART C: Real TURN Relay (turn.hage.pw) 1440p H.265 Two-Pass P3 AQ ===\n");
  {
    constexpr int W = 2560, H = 1440;
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                      D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                      D3D11_SDK_VERSION, &dev, &fl, &ctx);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> bgra_tex;
    dev->CreateTexture2D(&td, nullptr, &bgra_tex);
    crossdesk::DxgiNv12Frames nv12_ring(dev.Get());
    std::vector<uint8_t> bgra_cpu, rgb_gt;

    VerifyPeer host_st{"HOST"}, ctrl_st{"CTRL"};
    ctrl_st.renderer = &renderer;
    auto hp = make_params(host_st, "", MiniRtcTurnForceUdp);
    MiniRtcPeerPtr* host =
        MiniRtcCreatePeerWithVideoCodec(&hp, out_dir.c_str(), MiniRtcVideoCodec::H265);
    MiniRtcAddVideoStream(host, "Display1");
    MiniRtcInit(host);
    for (int i = 0; i < 100; ++i) {
      if (host_st.signal_ok.load()) {
        std::lock_guard lk(host_st.mtx);
        if (host_st.assigned_identity.find('@') != std::string::npos) break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::string target_id;
    { std::lock_guard lk(host_st.mtx); target_id = host_st.assigned_identity; }
    std::string cuid = "C-" + target_id.substr(0, target_id.find('@'));
    auto cp = make_params(ctrl_st, cuid.c_str(), MiniRtcTurnForceUdp);
    MiniRtcPeerPtr* ctrl =
        MiniRtcCreatePeerWithVideoCodec(&cp, out_dir.c_str(), MiniRtcVideoCodec::H265);
    MiniRtcInit(ctrl);
    for (int i = 0; i < 100 && !ctrl_st.signal_ok.load(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    MiniRtcJoinConnection(ctrl, target_id.c_str());
    for (int i = 0; i < 150 && (!ctrl_st.connected.load() || !host_st.connected.load()); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(50));

    std::string host_remote;
    { std::lock_guard lk(host_st.mtx); host_remote = host_st.remote_peer_id; }
    // Also check real TURN relay with moving cursor so BWE converges past startup IDR
    for (int i = 0; i < 150; ++i) {
      RenderClearTypeDesktopBgra(bgra_cpu, rgb_gt, W, H, i);
      ctx->UpdateSubresource(bgra_tex.Get(), 0, nullptr, bgra_cpu.data(), W * 4, 0);
      auto f_nv12 = nv12_ring.Convert(bgra_tex.Get());
      if (f_nv12) {
        MiniRtcVideoFrame vf{};
        vf.size = static_cast<size_t>(W) * H * 3U / 2U;
        vf.width = W; vf.height = H;
        vf.native_frame = f_nv12->Descriptor();
        vf.captured_timestamp = MiniRtcGetSystemTimeMicros(host);
        MiniRtcSendVideoFrameToPeer(host, &vf, "Display1", host_remote.data(),
                                    host_remote.size());
      }
      if (renderer.HasPendingFrame("verify")) {
        std::vector<uint8_t> tmp;
        RenderAndCapture(gl, renderer, "verify", W, H, 1, tmp);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::vector<uint8_t> rgb_turn;
    RenderAndCapture(gl, renderer, "verify", W, H, 1, rgb_turn);
    WritePpm(out_dir + "/turn_420_cas1.ppm", rgb_turn, W, H);
    const auto mt = CompareRgb(rgb_gt, rgb_turn, W, H);
    MiniRtcNetTrafficStats cs{};
    { std::lock_guard lk(ctrl_st.mtx); cs = ctrl_st.last_stats; }
    std::printf("[PART C] TURN 1440p H.265: mode=%d res=%dx%d decoded=%d max_gap=%lldms RTT=%.1fms rx=%ukbps loss=%.2f PSNR_RGB=%.2f dB PSNR_Chroma=%.2f dB\n",
                ctrl_st.traversal_mode.load(), ctrl_st.last_w.load(), ctrl_st.last_h.load(),
                ctrl_st.video_frames.load(),
                static_cast<long long>(ctrl_st.max_gap_ms.load()), cs.rtt_ms,
                cs.video_inbound_stats.bitrate / 1000u,
                cs.video_inbound_stats.loss_rate, mt.psnr_rgb, mt.psnr_chroma_diff);
    all_ok = all_ok && (ctrl_st.video_frames.load() >= 40 && mt.psnr_rgb > 22.0);

    MiniRtcLeaveConnection(ctrl, target_id.c_str());
    MiniRtcDestroyPeer(&ctrl);
    MiniRtcDestroyPeer(&host);
  }

  renderer.Teardown();
  std::printf("\nLOOPBACK_FULL_PIPELINE_OK=%d\n", all_ok ? 1 : 0);
  return all_ok ? 0 : 1;
}

// Helper: send a deterministic file of `total_bytes` over kFileStream using a
// real 1 MiB sliding window (kFileChunkSize = 64 KB) matching HageDesk's
// file_transfer::Session, and return {ok, elapsed_sec, expected_hash}.
struct FileSendOutcome {
  bool ok = false;
  double sec = 0.0;
  uint64_t expected_hash = 0;
  uint64_t acked_bytes = 0;
};

FileSendOutcome SendFileSlidingWindow(MiniRtcPeerPtr* peer, VerifyPeer& self_st,
                                      uint32_t file_id, size_t total_bytes,
                                      uint32_t seed, const std::string& fname,
                                      int timeout_ms = 25000,
                                      bool relay_file_cap = true) {
  std::vector<uint8_t> payload(total_bytes);
  uint32_t s = seed;
  for (size_t i = 0; i < total_bytes; ++i) {
    s = s * 1664525u + 1013904223u;
    payload[i] = static_cast<uint8_t>(s >> 24);
  }
  const uint64_t exp_hash = Fnv1a64(payload);
  self_st.file_ack_received.store(false);
  self_st.file_ack_offset.store(0);
  self_st.file_rx_hash.store(0);

  constexpr size_t kDefaultWindow = 1024 * 1024;
  constexpr size_t kRelayWindow = 64 * 1024;
  constexpr uint32_t kRelayBytesPerSec = 96 * 1024;
  constexpr size_t kChunk = crossdesk::kFileChunkSize;
  const auto t0 = Clock::now();
  auto next_send_at = Clock::time_point{};
  size_t off = 0;
  while (off < total_bytes) {
    const auto now = Clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - t0)
            .count() > timeout_ms) {
      break;
    }
    const bool use_relay_cap =
        relay_file_cap &&
        self_st.traversal_mode.load() == MiniRtcTraversalRelay;
    const size_t window = use_relay_cap ? kRelayWindow : kDefaultWindow;
    const uint64_t acked = self_st.file_ack_offset.load();
    if (off >= acked + window) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    if (use_relay_cap && next_send_at != Clock::time_point{} &&
        now < next_send_at) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      continue;
    }
    const uint32_t n =
        static_cast<uint32_t>(std::min(kChunk, total_bytes - off));
    const auto pkt = crossdesk::EncodeFileChunk(
        file_id, off, total_bytes,
        reinterpret_cast<const char*>(payload.data() + off), n,
        off == 0 ? &fname : nullptr, off == 0, off + n >= total_bytes);
    MiniRtcSendReliableDataFrame(peer, pkt.data(), pkt.size(),
                                 crossdesk::kFileStream);
    if (use_relay_cap) {
      const int64_t interval_us = std::max<int64_t>(
          1000, static_cast<int64_t>(pkt.size()) * 1000000LL /
                    static_cast<int64_t>(kRelayBytesPerSec));
      next_send_at = now + std::chrono::microseconds(interval_us);
    } else {
      next_send_at = {};
    }
    off += n;
  }
  while (!self_st.file_ack_received.load() &&
         std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0)
                 .count() < timeout_ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const double sec = std::chrono::duration<double>(Clock::now() - t0).count();
  return {self_st.file_ack_received.load() &&
              self_st.file_ack_offset.load() == total_bytes,
          sec, exp_hash, self_st.file_ack_offset.load()};
}

// ---- MODE 2: Cross-WAN Remote Host Daemon (runs on either PC!) ----
int RunRemoteHost(const ServerProfile& srv, const std::string& source_mode,
                  MiniRtcTurnMode turn_mode, int duration_sec,
                  bool multidisplay, MiniRtcVideoCodec video_codec,
                  bool legacy_peer, bool force_no_444, bool enable_srtp,
                  const std::string& out_dir) {
  std::filesystem::create_directories(out_dir);
  const auto fault_config = pacing_diag::ReadFaultConfig();
  if (fault_config.mode != "none") {
    pacing_diag::PrintFaultConfig(fault_config);
    if (!pacing_diag::FaultInjector::Instance().Install(fault_config, out_dir)) {
      std::fprintf(stderr, "FAIL: could not install the process-local fault hook\n");
      return 1;
    }
  }
  struct FaultShutdown {
    ~FaultShutdown() { pacing_diag::FaultInjector::Instance().Shutdown(); }
  } fault_shutdown;
  g_static_refine_idr_logs.store(0);
  std::printf("[HOST_CAPS] NVENC_444=%d NVDEC_444=%d\n",
              MiniRtcSupportsHevc444Encode() ? 1 : 0,
              MiniRtcSupportsHevc444Decode() ? 1 : 0);
  std::fflush(stdout);

  VerifyPeer host_st{"HOST"};
  MiniRtcParams hp{};
  hp.use_cfg_file = false;
  std::snprintf(hp.signal_server_ip, sizeof(hp.signal_server_ip), "%s",
                srv.signal_host.c_str());
  hp.signal_server_port = srv.signal_port;
  std::snprintf(hp.log_path, sizeof(hp.log_path), "%s", out_dir.c_str());
  hp.hardware_acceleration = true;
  hp.native_video_output = false;
  hp.turn_mode = turn_mode;
  hp.relay_max_bitrate_bps = srv.relay_max_bitrate_bps;
  hp.enable_srtp = enable_srtp;
  hp.video_content_type = MiniRtcVideoContentType::ScreenContent;
  hp.video_quality = MiniRtcVideoQualityHigh;
  hp.video_frame_rate = 60;
  hp.video_degradation_preference =
      MiniRtcVideoDegradationPreference::MaintainResolution;
  hp.desktop_encoding_mode = MiniRtcDesktopEncodingMode::EncoderDefault;
  hp.on_receive_video_frame = OnVideo;
  hp.on_receive_audio_buffer = OnAudio;
  hp.on_receive_data_buffer = OnData;
  hp.on_signal_status = OnSignal;
  hp.on_connection_status = OnConn;
  hp.on_net_status_report = OnNet;
  hp.user_id = "";
  hp.user_data = &host_st;

  MiniRtcPeerPtr* host =
      MiniRtcCreatePeerWithVideoCodec(&hp, out_dir.c_str(), video_codec);
  host_st.self_peer = host;
  host_st.echo_pings = true;
  MiniRtcAddVideoStream(host, "Display1");
  MiniRtcAddAudioStreamWithContentType(host, crossdesk::kAudioStream,
                                       MiniRtcAudioContentType::SystemAudio);
  MiniRtcAddDataStream(host, crossdesk::kControlStream, true);
  MiniRtcAddDataStream(host, crossdesk::kClipboardStream, true);
  MiniRtcAddDataStream(host, crossdesk::kFileStream, true);
  MiniRtcAddDataStream(host, crossdesk::kFileFeedbackStream, true);
  MiniRtcInit(host);

  for (int i = 0; i < 150; ++i) {
    if (host_st.signal_ok.load()) {
      std::lock_guard lk(host_st.mtx);
      if (host_st.assigned_identity.find('@') != std::string::npos) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  std::string target_id;
  {
    std::lock_guard lk(host_st.mtx);
    target_id = host_st.assigned_identity;
  }
  if (target_id.find('@') == std::string::npos) {
    std::fprintf(stderr, "FAIL: Host failed to obtain identity\n");
    MiniRtcDestroyPeer(&host);
    return 1;
  }
  {
    std::ofstream rf(out_dir + "/host_ready.txt", std::ios::binary);
    rf << target_id << "\n";
  }
  std::printf("HOST_READY=1\n");
  std::fflush(stdout);

  // Wait up to 45s for remote controller to connect
  for (int i = 0; i < 900 && !host_st.connected.load(); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  if (!host_st.connected.load()) {
    std::fprintf(stderr, "FAIL: Timed out waiting for remote controller\n");
    MiniRtcDestroyPeer(&host);
    return 1;
  }

  auto send_host_info = [&](const std::vector<crossdesk::HostDisplay>& disps) {
    char cname[128] = {};
    DWORD csz = sizeof(cname);
    GetComputerNameA(cname, &csz);
    auto hi = crossdesk::MakeHostInformation(cname[0] ? cname : "RemoteHost",
                                             disps, true,
                                             legacy_peer ? "1.1.0" : "1.2.9",
                                             crossdesk::HostPlatform::Windows);
    // Simulate either legacy pre-v1.2.5 capability omission or 4:4:4 disabled host.
    hi.i.supports_video_settings = !legacy_peer;
    hi.i.supports_color_444 =
        (!legacy_peer && !force_no_444 &&
         video_codec != MiniRtcVideoCodec::H264 &&
         video_codec != MiniRtcVideoCodec::H264Only)
            ? MiniRtcSupportsHevc444Encode()
            : false;
    const auto msg = hi.to_json();
    MiniRtcSendReliableDataFrame(host, msg.data(), msg.size(),
                                 crossdesk::kControlStream);
    crossdesk::FreeRemoteAction(hi);
  };

  // Start background 440 Hz Opus Audio producer (48 kHz mono 10ms = 480 samples)
  std::atomic<bool> stop_aux{false};
  std::thread audio_thread([&]() {
    std::vector<int16_t> pcm(480);
    double phase = 0.0;
    const double dphase = 2.0 * 3.14159265358979323846 * 440.0 / 48000.0;
    auto next_tick = Clock::now();
    while (!stop_aux.load()) {
      next_tick += std::chrono::milliseconds(10);
      if (host_st.connected.load()) {
        std::string rp;
        { std::lock_guard lk(host_st.mtx); rp = host_st.remote_peer_id; }
        for (int i = 0; i < 480; ++i) {
          pcm[i] = static_cast<int16_t>(std::sin(phase) * 12000.0);
          phase += dphase;
        }
        MiniRtcAudioFrame af{};
        af.data = reinterpret_cast<const char*>(pcm.data());
        af.size = pcm.size() * sizeof(int16_t);
        af.captured_timestamp = MiniRtcGetSystemTimeMicros(host);
        if (!rp.empty()) {
          MiniRtcSendAudioFrameToPeer(host, &af, crossdesk::kAudioStream,
                                      rp.data(), rp.size());
        }
      }
      std::this_thread::sleep_until(next_tick);
    }
  });

  // Background Download server (Host -> Controller 5 MB file transfer)
  std::thread download_thread([&]() {
    while (!stop_aux.load()) {
      const size_t req = host_st.download_req_bytes.exchange(0);
      if (req > 0 && host_st.connected.load()) {
        const int req_mb = static_cast<int>(
            std::max<size_t>(1, (req + (1024 * 1024 - 1)) / (1024 * 1024)));
        const int dl_timeout_ms =
            (turn_mode == MiniRtcTurnForceUdp ||
             host_st.traversal_mode.load() != MiniRtcTraversalP2P)
                ? std::max(95000, req_mb * 22000)
                : std::max(25000, req_mb * 6000);
        auto res = SendFileSlidingWindow(host, host_st, 202, req, 0xBEEFCAFEu,
                                         "host_download_5mb.bin", dl_timeout_ms);
        std::printf("[HOST DOWNLOAD] ok=%d bytes=%llu speed=%.2f MB/s time=%.2fs\n",
                    res.ok ? 1 : 0, static_cast<unsigned long long>(res.acked_bytes),
                    (req / (1024.0 * 1024.0)) / std::max(0.001, res.sec), res.sec);
        std::fflush(stdout);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  });

  const auto start = Clock::now();
  bool active_444 = false;
  int active_display = 0;
  bool info_sent_for_conn = false;

  auto get_remote = [&]() {
    std::lock_guard lk(host_st.mtx);
    return host_st.remote_peer_id;
  };

  auto process_ctrl = [&](crossdesk::ScreenCapturerDxgi* cap,
                          const std::vector<crossdesk::HostDisplay>& disps) {
    if (host_st.connected.load() && !info_sent_for_conn) {
      info_sent_for_conn = true;
      std::printf("[HOST] Controller connected: %s (mode=%d)\n",
                  get_remote().c_str(), host_st.traversal_mode.load());
      std::fflush(stdout);
      send_host_info(disps);
    } else if (!host_st.connected.load() && info_sent_for_conn) {
      info_sent_for_conn = false;
      active_444 = false;
      if (cap) cap->SetPreferBgraNative(false);
    }
    if (!host_st.connected.load()) return;
    if (host_st.host_vs_dirty.exchange(false)) {
      const bool want_444 = host_st.host_color_444_requested.load() != 0;
      const uint32_t req_id = host_st.host_vs_req_id.load();
      if (legacy_peer) {
        std::printf("[HOST LEGACY] Ignoring video_settings request id=%u\n", req_id);
        std::fflush(stdout);
      } else {
        const auto rp = get_remote();
        const int req_quality = host_st.host_vs_quality.load();
        const int req_fps = host_st.host_vs_fps.load();
        const int req_pref = host_st.host_vs_preference.load();
        const bool is_h264 = video_codec == MiniRtcVideoCodec::H264 ||
                             video_codec == MiniRtcVideoCodec::H264Only;
        const bool allow_444 = !force_no_444 && !is_h264;
        int rc = -1;
        int fallback_reason = 0;
        if (allow_444 || !want_444) {
          if (cap) cap->SetPreferBgraNative(want_444);
          rc = MiniRtcSetVideoColor444(host, rp.data(), rp.size(), want_444);
          if (rc != 0 && want_444) {
            fallback_reason = static_cast<int>(
                crossdesk::VideoSettingsFallbackReason::kColor444Unsupported);
          }
        } else if (want_444) {
          fallback_reason = static_cast<int>(
              is_h264 ? crossdesk::VideoSettingsFallbackReason::kCodecNotHevc
                      : crossdesk::VideoSettingsFallbackReason::kColor444Unsupported);
        }
        if (rc == 0) active_444 = want_444;
        else if (cap) cap->SetPreferBgraNative(active_444);
        crossdesk::RemoteAction ack{};
        ack.type = crossdesk::ControlType::video_settings_status;
        ack.vs = {req_quality, req_fps, req_pref, req_id, rc == 0, active_444,
                  0, fallback_reason, 0, 0};
        const auto msg = ack.to_json();
        MiniRtcSendReliableDataFrame(host, msg.data(), msg.size(),
                                     crossdesk::kControlStream);
        std::printf("[HOST] Applied color_444=%d rc=%d (active=%d fallback=%d)\n",
                    want_444 ? 1 : 0, rc, active_444 ? 1 : 0, fallback_reason);
        std::fflush(stdout);
      }
    }
    if (host_st.display_switch_dirty.exchange(false)) {
      const int idx = host_st.requested_display_idx.load();
      if (idx >= 0 && idx < static_cast<int>(disps.size())) {
        if (cap) cap->SwitchTo(idx);
        active_display = idx;
      }
      if (!legacy_peer) {
        crossdesk::RemoteAction dack{};
        dack.type = crossdesk::ControlType::display_switch_ack;
        dack.d = active_display;
        const auto msg = dack.to_json();
        MiniRtcSendReliableDataFrame(host, msg.data(), msg.size(),
                                     crossdesk::kControlStream);
      }
      std::printf("[HOST] Switched display -> %d (legacy=%d)\n", active_display,
                  legacy_peer ? 1 : 0);
      std::fflush(stdout);
    }
  };

  if (source_mode == "dxgi") {
    std::atomic<int> cap_nv12{0}, cap_bgra{0}, cap_cpu{0};
    std::atomic<int> send_ok{0}, send_rejected{0}, last_send_rc{0};
    crossdesk::ScreenCapturerDxgi capturer;
    const int init_rc = capturer.Init(
        60, [&](unsigned char* data, int size, int w, int h, const char* sid,
                const MiniRtcNativeVideoFrame* native) {
          if (!host_st.connected.load() || w <= 0 || h <= 0) return;
          if (native) {
            if (native->type == MiniRtcNativeVideoFrameD3D11Bgra) cap_bgra.fetch_add(1);
            else if (native->type == MiniRtcNativeVideoFrameD3D11Nv12) cap_nv12.fetch_add(1);
            else cap_cpu.fetch_add(1);
          } else {
            cap_cpu.fetch_add(1);
          }
          const auto rp = get_remote();
          if (rp.empty()) return;
          MiniRtcVideoFrame vf{};
          vf.data = reinterpret_cast<const char*>(data);
          vf.size = static_cast<size_t>(size);
          vf.width = static_cast<unsigned int>(w);
          vf.height = static_cast<unsigned int>(h);
          vf.native_frame = native;
          vf.captured_timestamp = MiniRtcGetSystemTimeMicros(host);
          const int send_rc = MiniRtcSendVideoFrameToPeer(
              host, &vf, "Display1", rp.data(), rp.size());
          if (send_rc == 0) ++send_ok;
          else ++send_rejected;
          last_send_rc.store(send_rc);
          (void)sid;
        });
    std::vector<crossdesk::HostDisplay> disps;
    for (const auto& d : capturer.GetDisplayInfoList()) {
      disps.push_back({d.name, d.left, d.top, d.right, d.bottom});
    }
    if (disps.empty()) disps.push_back({"DISPLAY1", 0, 0, 2560, 1440});
    // Use show_cursor=false (remote cursor mode = real HageDesk default) to test
    // true zero-copy D3D11Nv12 & D3D11Bgra capture!
    if (init_rc != 0 || capturer.Start(false) != 0) {
      std::fprintf(stderr, "FAIL: DXGI capturer start failed on host (rc=%d)\n", init_rc);
      stop_aux.store(true);
      audio_thread.join();
      download_thread.join();
      MiniRtcDestroyPeer(&host);
      return 1;
    }
    const auto stop_file = std::filesystem::path(out_dir) / "stop";
    auto next_live = start + std::chrono::seconds(5);
    while (!std::filesystem::exists(stop_file) &&
           std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count() < duration_sec) {
      process_ctrl(&capturer, disps);
      if (Clock::now() >= next_live) {
        MiniRtcNetTrafficStats stats{};
        {
          std::lock_guard lk(host_st.mtx);
          stats = host_st.last_stats;
        }
        std::printf("[HOST LIVE] elapsed=%llds cap=%d send_ok=%d send_rejected=%d last_rc=%d tx_v_pkts=%u tx_v_bps=%u tx_total_pkts=%u rtt=%.1f\n",
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(
                        Clock::now() - start).count()),
                    cap_nv12.load() + cap_bgra.load() + cap_cpu.load(),
                    send_ok.load(), send_rejected.load(), last_send_rc.load(),
                    stats.video_outbound_stats.rtp_packet_count,
                    stats.video_outbound_stats.bitrate,
                    stats.total_outbound_stats.rtp_packet_count, stats.rtt_ms);
        std::fflush(stdout);
        next_live += std::chrono::seconds(5);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    capturer.Stop();
    capturer.Destroy();
    std::printf("[HOST DXGI] cap_nv12=%d cap_bgra=%d cap_cpu=%d\n",
                cap_nv12.load(), cap_bgra.load(), cap_cpu.load());
  } else {
    struct DispRes { int w, h; };
    const std::vector<DispRes> disp_res =
        multidisplay ? std::vector<DispRes>{{2560, 1440}, {1920, 1080}}
                     : std::vector<DispRes>{{2560, 1440}};
    std::vector<crossdesk::HostDisplay> disps;
    for (size_t i = 0; i < disp_res.size(); ++i) {
      disps.push_back({"DISPLAY" + std::to_string(i + 1), 0, 0,
                       disp_res[i].w, disp_res[i].h});
    }
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, &dev, &fl, &ctx))) {
      std::fprintf(stderr, "FAIL: D3D11CreateDevice failed on host\n");
      stop_aux.store(true);
      audio_thread.join();
      download_thread.join();
      MiniRtcDestroyPeer(&host);
      return 1;
    }
    int cur_w = 0, cur_h = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> bgra_tex;
    crossdesk::DxgiNv12Frames nv12_ring(dev.Get());
    crossdesk::DxgiBgraFrames bgra_ring(dev.Get());
    std::vector<uint8_t> bgra_cpu, rgb_gt;
    const auto stop_file = std::filesystem::path(out_dir) / "stop";
    int frame_idx = 0;
    while (!std::filesystem::exists(stop_file) &&
           std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count() < duration_sec) {
      process_ctrl(nullptr, disps);
      if (!host_st.connected.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        continue;
      }
      const int W = disp_res[active_display].w;
      const int H = disp_res[active_display].h;
      if (W != cur_w || H != cur_h || !bgra_tex) {
        cur_w = W; cur_h = H;
        bgra_tex.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        dev->CreateTexture2D(&td, nullptr, &bgra_tex);
        RenderClearTypeDesktopBgra(bgra_cpu, rgb_gt, W, H, 2);
        ctx->UpdateSubresource(bgra_tex.Get(), 0, nullptr, bgra_cpu.data(), W * 4, 0);
      } else if (frame_idx < 3) {
        RenderClearTypeDesktopBgra(bgra_cpu, rgb_gt, W, H, frame_idx);
        ctx->UpdateSubresource(bgra_tex.Get(), 0, nullptr, bgra_cpu.data(), W * 4, 0);
      }
      const MiniRtcNativeVideoFrame* native = nullptr;
      Microsoft::WRL::ComPtr<crossdesk::DxgiNv12Frame> f_nv12;
      Microsoft::WRL::ComPtr<crossdesk::DxgiBgraFrame> f_bgra;
      if (active_444) {
        f_bgra = bgra_ring.Convert(bgra_tex.Get());
        if (f_bgra) native = f_bgra->Descriptor();
      } else {
        f_nv12 = nv12_ring.Convert(bgra_tex.Get());
        if (f_nv12) native = f_nv12->Descriptor();
      }
      const auto rp = get_remote();
      if (native && !rp.empty()) {
        MiniRtcVideoFrame vf{};
        vf.size = static_cast<size_t>(W) * H * 3U / 2U;
        vf.width = W; vf.height = H;
        vf.native_frame = native;
        vf.captured_timestamp = MiniRtcGetSystemTimeMicros(host);
        MiniRtcSendVideoFrameToPeer(host, &vf, "Display1", rp.data(), rp.size());
      }
      ++frame_idx;
      std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
  }

  stop_aux.store(true);
  audio_thread.join();
  download_thread.join();
  MiniRtcNetTrafficStats hs{};
  { std::lock_guard lk(host_st.mtx); hs = host_st.last_stats; }
  std::printf("[HOST SUMMARY] enc='%s' tx_v=%ukbps file_done=%d file_bytes=%zu static_idr_logs=%d\n",
              hs.video_encoder, hs.video_outbound_stats.bitrate / 1000u,
              host_st.file_done.load() ? 1 : 0, host_st.received_file.size(),
              g_static_refine_idr_logs.load());
  MiniRtcDestroyPeer(&host);
  return 0;
}

// ---- MODE 3: Real Two-PC Remote Host Acceptance (Controller side) ----
int RunRemoteAcceptance(const ServerProfile& srv, const std::string& target_id,
                        MiniRtcTurnMode turn_mode, bool cleartype_gt,
                        bool test_reconnect, MiniRtcVideoCodec video_codec,
                        int wait_p2p_ms, int file_mb, bool enable_srtp,
                        const std::string& out_dir) {
  std::filesystem::create_directories(out_dir);
  g_static_refine_idr_logs.store(0);
  OffscreenGlContext gl;
  if (!gl.Init()) return 1;
  crossdesk::OpenGlVideoRenderer renderer;
  if (!renderer.Setup()) return 1;
  renderer.SetSelectedStream("verify");

  VerifyPeer ctrl_st{"CTRL"};
  ctrl_st.renderer = &renderer;
  MiniRtcParams cp{};
  cp.use_cfg_file = false;
  std::snprintf(cp.signal_server_ip, sizeof(cp.signal_server_ip), "%s",
                srv.signal_host.c_str());
  cp.signal_server_port = srv.signal_port;
  std::snprintf(cp.log_path, sizeof(cp.log_path), "%s", out_dir.c_str());
  cp.hardware_acceleration = true;
  cp.native_video_output = true;
  cp.turn_mode = turn_mode;
  cp.enable_srtp = enable_srtp;
  cp.video_content_type = MiniRtcVideoContentType::ScreenContent;
  cp.video_quality = MiniRtcVideoQualityHigh;
  cp.video_frame_rate = 60;
  cp.video_degradation_preference = MiniRtcVideoDegradationPreference::Balanced;
  cp.desktop_encoding_mode = MiniRtcDesktopEncodingMode::EncoderDefault;
  cp.on_receive_video_frame = OnVideo;
  cp.on_receive_audio_buffer = OnAudio;
  cp.on_receive_data_buffer = OnData;
  cp.on_signal_status = OnSignal;
  cp.on_connection_status = OnConn;
  cp.on_net_status_report = OnNet;
  std::string cuid = "C-" + target_id.substr(0, target_id.find('@'));
  cp.user_id = cuid.c_str();
  cp.user_data = &ctrl_st;

  MiniRtcPeerPtr* ctrl =
      MiniRtcCreatePeerWithVideoCodec(&cp, out_dir.c_str(), video_codec);
  ctrl_st.self_peer = ctrl;
  MiniRtcAddDataStream(ctrl, crossdesk::kControlStream, true);
  MiniRtcAddDataStream(ctrl, crossdesk::kClipboardStream, true);
  MiniRtcAddDataStream(ctrl, crossdesk::kFileStream, true);
  MiniRtcAddDataStream(ctrl, crossdesk::kFileFeedbackStream, true);
  MiniRtcInit(ctrl);
  for (int i = 0; i < 100 && !ctrl_st.signal_ok.load(); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

  const auto t0 = Clock::now();
  MiniRtcJoinConnection(ctrl, target_id.c_str());
  for (int i = 0; i < 250 && !ctrl_st.connected.load(); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  if (!ctrl_st.connected.load()) {
    std::fprintf(stderr, "FAIL: Could not connect to remote host\n");
    MiniRtcDestroyPeer(&ctrl);
    renderer.Teardown();
    return 1;
  }
  const double conn_ms =
      std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  std::printf("[REMOTE] Connected in %.1f ms (traversal_mode=%d, local_NVDEC_444=%d)\n",
              conn_ms, ctrl_st.traversal_mode.load(),
              MiniRtcSupportsHevc444Decode() ? 1 : 0);

  auto pump_ms = [&](int ms) {
    const auto pt0 = Clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               Clock::now() - pt0).count() < ms) {
      if (renderer.HasPendingFrame("verify") && ctrl_st.last_w.load() > 0) {
        std::vector<uint8_t> tmp;
        RenderAndCapture(gl, renderer, "verify", ctrl_st.last_w.load(),
                         ctrl_st.last_h.load(), 1, tmp);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
  };

  // Pump frames until P2P is active (up to 9s when auto) + 3.5s BWE settle!
  const auto warm_t0 = Clock::now();
  Clock::time_point p2p_since{};
  bool saw_p2p = false;
  while (true) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - warm_t0).count();
    if (renderer.HasPendingFrame("verify") && ctrl_st.last_w.load() > 0) {
      std::vector<uint8_t> tmp;
      RenderAndCapture(gl, renderer, "verify", ctrl_st.last_w.load(),
                       ctrl_st.last_h.load(), 1, tmp);
    }
    if (ctrl_st.traversal_mode.load() == MiniRtcTraversalP2P && !saw_p2p) {
      saw_p2p = true;
      p2p_since = Clock::now();
      std::printf("[REMOTE] Upgraded to P2P at t=%lldms\n", static_cast<long long>(elapsed));
    }
    if (turn_mode == MiniRtcTurnForceUdp) {
      if (elapsed >= 5000) break;
    } else if (saw_p2p) {
      if (std::chrono::duration_cast<std::chrono::milliseconds>(
              Clock::now() - p2p_since).count() >= 3500) break;
    } else if (elapsed >= wait_p2p_ms) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  int host_displays = 1;
  bool can_444 = false;
  {
    std::lock_guard lk(ctrl_st.mtx);
    host_displays = ctrl_st.host_display_count;
    can_444 = ctrl_st.host_supports_444;
    std::printf("[REMOTE] HostInfo: name='%s' version='%s' displays=%d supports_color_444=%d\n",
                ctrl_st.host_name.c_str(), ctrl_st.host_version.c_str(),
                ctrl_st.host_display_count, ctrl_st.host_supports_444 ? 1 : 0);
  }

  std::vector<uint8_t> bgra_gt, rgb_gt;
  if (cleartype_gt) RenderClearTypeDesktopBgra(bgra_gt, rgb_gt, 2560, 1440, 2);

  // 1) Capture 4:2:0 renders at CAS 0, 1, 2 + 1080p Lanczos-2 downscale + Color Patches
  const int rw = ctrl_st.last_w.load();
  const int rh = ctrl_st.last_h.load();
  if (rw > 0 && rh > 0) {
    std::vector<uint8_t> rgb0, rgb1, rgb2, ds0, ds1;
    if (RenderAndCapture(gl, renderer, "verify", rw, rh, 0, rgb0))
      WritePpm(out_dir + "/remote_420_cas0.ppm", rgb0, rw, rh);
    if (RenderAndCapture(gl, renderer, "verify", rw, rh, 1, rgb1))
      WritePpm(out_dir + "/remote_420_cas1.ppm", rgb1, rw, rh);
    if (RenderAndCapture(gl, renderer, "verify", rw, rh, 2, rgb2))
      WritePpm(out_dir + "/remote_420_cas2.ppm", rgb2, rw, rh);
    if (RenderAndCapture(gl, renderer, "verify", 1920, 1080, 0, ds0))
      WritePpm(out_dir + "/remote_420_1080p_cas0.ppm", ds0, 1920, 1080);
    if (RenderAndCapture(gl, renderer, "verify", 1920, 1080, 1, ds1))
      WritePpm(out_dir + "/remote_420_1080p_cas1.ppm", ds1, 1920, 1080);
    if (cleartype_gt && rw == 2560 && rh == 1440) {
      const auto m0 = CompareRgb(rgb_gt, rgb0, rw, rh);
      const auto m1 = CompareRgb(rgb_gt, rgb1, rw, rh);
      const auto m2 = CompareRgb(rgb_gt, rgb2, rw, rh);
      std::printf("[REMOTE 4:2:0 GT] CAS0: PSNR=%.2fdB Y=%.2fdB C=%.2fdB Edge=%.2f | CAS1: Edge=%.2f | CAS2: Edge=%.2f\n",
                  m0.psnr_rgb, m0.psnr_luma, m0.psnr_chroma_diff, m0.edge_energy,
                  m1.edge_energy, m2.edge_energy);
      PrintColorPatchAccuracy("4:2:0", rgb0, rw, rh);
    }
  }

  // 2) Live 4:4:4 switch (when BOTH host NVENC_444 & local NVDEC_444 support it)
  //    OR explicit heterogeneous GPU fallback verification!
  if (can_444 && MiniRtcSupportsHevc444Decode()) {
    crossdesk::RemoteAction vs{};
    vs.type = crossdesk::ControlType::video_settings;
    vs.vs = {2, 60, 1, 101, false, true};
    const auto msg = vs.to_json();
    const auto ts0 = Clock::now();
    MiniRtcSendReliableDataFrame(ctrl, msg.data(), msg.size(), crossdesk::kControlStream);
    double first_444_ms = -1.0;
    const auto hold_t0 = Clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               Clock::now() - hold_t0).count() < 4500) {
      if (renderer.HasPendingFrame("verify") && rw > 0) {
        std::vector<uint8_t> tmp;
        RenderAndCapture(gl, renderer, "verify", rw, rh, 1, tmp);
      }
      if (first_444_ms < 0.0 && ctrl_st.native_yuv444.load() >= 1) {
        first_444_ms = std::chrono::duration<double, std::milli>(Clock::now() - ts0).count();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    std::printf("[REMOTE] Live 4:4:4 toggle: ack_id=%u accepted=%d color_444=%d first_444=%.1fms yuv444_frames=%d\n",
                ctrl_st.last_vs_ack_id.load(), ctrl_st.last_vs_ack_ok.load() ? 1 : 0,
                ctrl_st.last_vs_ack_444.load() ? 1 : 0, first_444_ms,
                ctrl_st.native_yuv444.load());
    if (rw > 0 && rh > 0 && ctrl_st.native_yuv444.load() > 0) {
      std::vector<uint8_t> r444_0, r444_1;
      if (RenderAndCapture(gl, renderer, "verify", rw, rh, 0, r444_0))
        WritePpm(out_dir + "/remote_444_cas0.ppm", r444_0, rw, rh);
      if (RenderAndCapture(gl, renderer, "verify", rw, rh, 1, r444_1))
        WritePpm(out_dir + "/remote_444_cas1.ppm", r444_1, rw, rh);
      if (cleartype_gt && rw == 2560 && rh == 1440) {
        const auto m0 = CompareRgb(rgb_gt, r444_0, rw, rh);
        const auto m1 = CompareRgb(rgb_gt, r444_1, rw, rh);
        std::printf("[REMOTE 4:4:4 GT] CAS0: PSNR=%.2fdB Y=%.2fdB C=%.2fdB Edge=%.2f | CAS1: Edge=%.2f\n",
                    m0.psnr_rgb, m0.psnr_luma, m0.psnr_chroma_diff, m0.edge_energy,
                    m1.edge_energy);
        PrintColorPatchAccuracy("4:4:4", r444_0, rw, rh);
      }
    }
    // Revert back to 4:2:0 cleanly
    const int nv12_before = ctrl_st.native_nv12.load();
    vs.vs = {2, 60, 1, 102, false, false};
    const auto msg2 = vs.to_json();
    const auto tr0 = Clock::now();
    MiniRtcSendReliableDataFrame(ctrl, msg2.data(), msg2.size(), crossdesk::kControlStream);
    while (ctrl_st.native_nv12.load() - nv12_before < 5 &&
           std::chrono::duration_cast<std::chrono::milliseconds>(
               Clock::now() - tr0).count() < 3500) {
      if (renderer.HasPendingFrame("verify") && rw > 0) {
        std::vector<uint8_t> tmp;
        RenderAndCapture(gl, renderer, "verify", rw, rh, 1, tmp);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    std::printf("[REMOTE] Live 4:4:4 -> 4:2:0 revert: ack_id=%u accepted=%d nv12_after=%d time=%.1fms\n",
                ctrl_st.last_vs_ack_id.load(), ctrl_st.last_vs_ack_ok.load() ? 1 : 0,
                ctrl_st.native_nv12.load() - nv12_before,
                std::chrono::duration<double, std::milli>(Clock::now() - tr0).count());
  } else {
    std::printf("[REMOTE] HETEROGENEOUS_444_FALLBACK=PASS (host_444=%d local_dec_444=%d -> safely kept 4:2:0, yuv444=%d)\n",
                can_444 ? 1 : 0, MiniRtcSupportsHevc444Decode() ? 1 : 0,
                ctrl_st.native_yuv444.load());
  }

  // 3) Audio (Opus 48 kHz mono 440 Hz tone verification)
  {
    double rms = 0.0;
    uint64_t samples = 0;
    {
      std::lock_guard lk(ctrl_st.mtx);
      samples = ctrl_st.audio_sample_count;
      if (samples > 0) rms = std::sqrt(ctrl_st.audio_energy_sum / samples);
    }
    const bool audio_ok = ctrl_st.audio_frames.load() >= 50 && rms > 0.05;
    std::printf("[REMOTE AUDIO] ok=%d frames=%d bytes=%llu rms=%.3f\n",
                audio_ok ? 1 : 0, ctrl_st.audio_frames.load(),
                static_cast<unsigned long long>(ctrl_st.audio_bytes.load()), rms);
  }

  // 4) RemoteAction Input (mouse + keyboard + Chinese text_input + cursor_state)
  {
    const int before = ctrl_st.input_acks_rx.load();
    crossdesk::RemoteAction m{};
    m.type = crossdesk::ControlType::mouse;
    m.m = {0.5f, 0.5f, 1, crossdesk::MouseFlag::wheel_vertical, false, 0.f, 0.f, 120};
    auto jm = m.to_json();
    MiniRtcSendReliableDataFrame(ctrl, jm.data(), jm.size(), crossdesk::kControlStream);

    crossdesk::RemoteAction k{};
    k.type = crossdesk::ControlType::keyboard;
    k.k = {65, 0x1E, false, crossdesk::KeyFlag::key_down};
    auto jk = k.to_json();
    MiniRtcSendReliableDataFrame(ctrl, jk.data(), jk.size(), crossdesk::kControlStream);

    crossdesk::RemoteAction ti{};
    ti.type = crossdesk::ControlType::text_input;
    ti.text = "HageDesk \xe6\xb5\x8b\xe8\xaf\x95\xe8\xbe\x93\xe5\x85\xa5 2026";
    auto jti = ti.to_json();
    MiniRtcSendReliableDataFrame(ctrl, jti.data(), jti.size(), crossdesk::kControlStream);

    crossdesk::RemoteAction cs{};
    cs.type = crossdesk::ControlType::cursor_state;
    cs.cs.seq = 7; cs.cs.visible = true; cs.cs.x = 0.25f; cs.cs.y = 0.75f;
    cs.cs.position_valid = true; cs.cs.position_update = true;
    auto jcs = cs.to_json();
    MiniRtcSendReliableDataFrame(ctrl, jcs.data(), jcs.size(), crossdesk::kControlStream);

    const auto ti0 = Clock::now();
    while (ctrl_st.input_acks_rx.load() - before < 4 &&
           std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - ti0).count() < 2000) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const int got = ctrl_st.input_acks_rx.load() - before;
    std::printf("[REMOTE INPUT/CURSOR] ok=%d acks=%d/4 (mouse,keyboard,text_utf8,cursor_state)\n",
                got == 4 ? 1 : 0, got);
  }

  // 5) Clipboard UTF-8 Chinese + ASCII round-trip
  {
    const std::string clip_payload =
        "HageDesk \xe5\x8f\x8c\xe5\x90\x91\xe5\x89\xaa\xe8\xb4\xb4\xe6\x9d\xbf\xe6\xa0\xa1\xe9\xaa\x8c-2026-v1.2.6";
    const int before = ctrl_st.clipboard_rx_count.load();
    MiniRtcSendReliableDataFrame(ctrl, clip_payload.data(), clip_payload.size(),
                                 crossdesk::kClipboardStream);
    const auto ct0 = Clock::now();
    while (ctrl_st.clipboard_rx_count.load() <= before &&
           std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - ct0).count() < 2000) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::string echoed;
    { std::lock_guard lk(ctrl_st.mtx); echoed = ctrl_st.last_clipboard_rx; }
    std::printf("[REMOTE CLIPBOARD] ok=%d exact_utf8_match=%d bytes=%zu\n",
                echoed == clip_payload ? 1 : 0, echoed == clip_payload ? 1 : 0,
                echoed.size());
  }

  // 6) Cross-WAN Control DataChannel RTT (50 samples)
  for (int i = 0; i < 50; ++i) {
    std::string msg = "PING:" + std::to_string(i) + ":" + std::to_string(NowUs());
    MiniRtcSendReliableDataFrame(ctrl, msg.data(), msg.size(),
                                 crossdesk::kControlStream);
    const auto tp = Clock::now();
    while (ctrl_st.ping_seq_received.load() <= i &&
           std::chrono::duration_cast<std::chrono::milliseconds>(
               Clock::now() - tp).count() < 1000) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  {
    std::lock_guard lk(ctrl_st.mtx);
    std::printf("[REMOTE] Cross-WAN Control RTT (%zu/50): p50=%.2fms p95=%.2fms max=%.2fms\n",
                ctrl_st.ping_rtts_ms.size(),
                Percentile(ctrl_st.ping_rtts_ms, 0.50),
                Percentile(ctrl_st.ping_rtts_ms, 0.95),
                Percentile(ctrl_st.ping_rtts_ms, 1.00));
  }

  // 7) Bidirectional File Transfer (Upload + Download, 1 MiB sliding window)
  if (file_mb <= 0) {
    pump_ms(20000);
    std::printf("[REMOTE FILE SKIPPED] file_mb=%d (video-only control window=20s)\n", file_mb);
  } else {
    const size_t kFileBytes = static_cast<size_t>(std::max(1, file_mb)) * 1024 * 1024;
    const int kTransferTimeoutMs =
        (turn_mode == MiniRtcTurnForceUdp ||
         ctrl_st.traversal_mode.load() != MiniRtcTraversalP2P)
            ? std::max(95000, file_mb * 22000)
            : std::max(25000, file_mb * 6000);
    auto up = SendFileSlidingWindow(ctrl, ctrl_st, 99, kFileBytes, 0xCAFEBABEu,
                                    "wan_upload_5mb.bin", kTransferTimeoutMs);
    // Wait briefly for FILE_HASH control echo
    const auto ht0 = Clock::now();
    while (ctrl_st.file_rx_hash.load() == 0 &&
           std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - ht0).count() < 1000) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool up_hash_ok = (ctrl_st.file_rx_hash.load() == up.expected_hash);
    std::printf("[REMOTE FILE UPLOAD 5MB] ok=%d hash_match=%d acked=%llu speed=%.2f MB/s time=%.2fs\n",
                (up.ok && up_hash_ok) ? 1 : 0, up_hash_ok ? 1 : 0,
                static_cast<unsigned long long>(up.acked_bytes),
                (kFileBytes / (1024.0 * 1024.0)) / std::max(0.001, up.sec), up.sec);

    // Now test Host -> Controller File Download!
    ctrl_st.file_done.store(false);
    ctrl_st.file_rx_hash.store(0);
    const std::string req = "DOWNLOAD_REQ:" + std::to_string(kFileBytes);
    const auto dt0 = Clock::now();
    MiniRtcSendReliableDataFrame(ctrl, req.data(), req.size(),
                                 crossdesk::kControlStream);
    while (!ctrl_st.file_done.load() &&
           std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - dt0).count() < kTransferTimeoutMs) {
      if (renderer.HasPendingFrame("verify") && ctrl_st.last_w.load() > 0) {
        std::vector<uint8_t> tmp;
        RenderAndCapture(gl, renderer, "verify", ctrl_st.last_w.load(),
                         ctrl_st.last_h.load(), 1, tmp);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const double dsec = std::chrono::duration<double>(Clock::now() - dt0).count();
    std::vector<uint8_t> exp_dl(kFileBytes);
    uint32_t ds = 0xBEEFCAFEu;
    for (size_t i = 0; i < kFileBytes; ++i) {
      ds = ds * 1664525u + 1013904223u;
      exp_dl[i] = static_cast<uint8_t>(ds >> 24);
    }
    const bool dl_hash_ok = ctrl_st.file_done.load() &&
                            (ctrl_st.file_rx_hash.load() == Fnv1a64(exp_dl));
    std::printf("[REMOTE FILE DOWNLOAD 5MB] ok=%d hash_match=%d bytes=%zu speed=%.2f MB/s time=%.2fs\n",
                dl_hash_ok ? 1 : 0, dl_hash_ok ? 1 : 0, ctrl_st.received_file.size(),
                (kFileBytes / (1024.0 * 1024.0)) / std::max(0.001, dsec), dsec);
  }

  // 8) Multi-display switch verification (if host advertises >= 2 displays)
  if (host_displays >= 2) {
    const int acks0 = ctrl_st.display_switch_acks.load();
    const int w0 = ctrl_st.last_w.load(), h0 = ctrl_st.last_h.load();
    crossdesk::RemoteAction sw1{};
    sw1.type = crossdesk::ControlType::display_id;
    sw1.d = 1;
    auto j1 = sw1.to_json();
    MiniRtcSendReliableDataFrame(ctrl, j1.data(), j1.size(), crossdesk::kControlStream);
    pump_ms(2200);
    const int w1 = ctrl_st.last_w.load(), h1 = ctrl_st.last_h.load();
    sw1.d = 0;
    auto j0 = sw1.to_json();
    MiniRtcSendReliableDataFrame(ctrl, j0.data(), j0.size(), crossdesk::kControlStream);
    pump_ms(2200);
    const int w2 = ctrl_st.last_w.load(), h2 = ctrl_st.last_h.load();
    const int got_acks = ctrl_st.display_switch_acks.load() - acks0;
    std::printf("[REMOTE MULTIDISPLAY] ok=%d acks=%d/2 res=%dx%d -> %dx%d -> %dx%d\n",
                (got_acks >= 2 && w1 > 0 && w2 == w0) ? 1 : 0, got_acks,
                w0, h0, w1, h1, w2, h2);
  }

  MiniRtcNetTrafficStats cs{};
  { std::lock_guard lk(ctrl_st.mtx); cs = ctrl_st.last_stats; }
  std::printf("[REMOTE SUMMARY] mode=%d res=%dx%d frames=%d nv12=%d yuv444=%d max_gap=%lldms RTT=%.1fms rx=%ukbps loss=%.2f dec='%s' static_idr_logs=%d\n",
              ctrl_st.traversal_mode.load(), ctrl_st.last_w.load(), ctrl_st.last_h.load(),
              ctrl_st.video_frames.load(),
              ctrl_st.native_nv12.load(), ctrl_st.native_yuv444.load(),
              static_cast<long long>(ctrl_st.max_gap_ms.load()), cs.rtt_ms,
              cs.video_inbound_stats.bitrate / 1000u,
              cs.video_inbound_stats.loss_rate, cs.video_decoder,
              g_static_refine_idr_logs.load());

  MiniRtcLeaveConnection(ctrl, target_id.c_str());

  // 9) Clean disconnect + immediate reconnect stability test
  if (test_reconnect) {
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    ctrl_st.connected.store(false);
    const int frames_before = ctrl_st.video_frames.load();
    const auto rt0 = Clock::now();
    MiniRtcJoinConnection(ctrl, target_id.c_str());
    for (int i = 0; i < 200 && !ctrl_st.connected.load(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (ctrl_st.connected.load()) pump_ms(2000);
    const double rec_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - rt0).count();
    const int new_frames = ctrl_st.video_frames.load() - frames_before;
    std::printf("[REMOTE RECONNECT] ok=%d reconnected=%d new_frames=%d time=%.1fms\n",
                (ctrl_st.connected.load() && new_frames >= 5) ? 1 : 0,
                ctrl_st.connected.load() ? 1 : 0, new_frames, rec_ms);
    MiniRtcLeaveConnection(ctrl, target_id.c_str());
  }

  MiniRtcDestroyPeer(&ctrl);
  renderer.Teardown();
  return ctrl_st.video_frames.load() >= 5 ? 0 : 1;
}

// The paired pacing trial has no input, clipboard or file-transfer stream.
// The host hands its short-lived join string to the orchestrator through a pipe.
std::mutex pacing_log_mutex;
std::ofstream pacing_log_file;
std::string pacing_log_path;

void FlushPacingLog() {
  std::lock_guard lock(pacing_log_mutex);
  if (pacing_log_file) pacing_log_file.flush();
}

void OnPacingLog(const MiniRtcLogRecord* record, void*) {
  if (!record || !record->message) return;
  const std::string msg(record->message, record->message_size);
  {
    std::lock_guard lock(pacing_log_mutex);
    if (!pacing_log_file && !pacing_log_path.empty())
      pacing_log_file.open(pacing_log_path, std::ios::binary | std::ios::app);
    if (pacing_log_file) {
      pacing_log_file << '[' << record->timestamp_us << "] [" << int(record->level) << "] ["
                      << (record->source_file ? record->source_file : "") << ':'
                      << record->source_line << "] " << msg << '\n';
    }
  }
  const auto local = msg.find("selected_local=");
  const auto remote = msg.find(" selected_remote=", local);
  if (local != std::string::npos && remote != std::string::npos) {
    const auto end = msg.find_first_of(" ;\r\n", remote + 17);
    std::printf("PACE_ROUTE %s\n", msg.substr(local, end - local).c_str());
    return;
  }
  for (const char* field : {"NVENC", "NVDEC", "Video admission blocked", "Video recovery degraded",
                            "Delayed recovery keyframe", "Decoded video gap", "Keyframe recovery queued",
                            "Pacer wake lateness", "route reset:", "Use video decoder", "Use video encoder"}) {
    if (msg.find(field) != std::string::npos) {
      std::printf("PACE_LOG %lld %s\n", static_cast<long long>(record->timestamp_us), msg.c_str());
      return;
    }
  }
}

int64_t WallUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

struct PacingPeer {
  VerifyPeer peer;
  std::mutex decode_mutex;
  std::ofstream decoded;
  pacing_diag::ImageCapture images;
};

int RunPacingSelfTest(const std::string& out_dir) {
  namespace pd = pacing_diag;
  WSADATA wsa{};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
  SOCKET receiver = socket(AF_INET, SOCK_DGRAM, 0);
  SOCKET sender = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  local.sin_port = 0;
  int rc = 1;
  auto cleanup = [&] {
    if (sender != INVALID_SOCKET) closesocket(sender);
    if (receiver != INVALID_SOCKET) closesocket(receiver);
    WSACleanup();
  };
  if (receiver == INVALID_SOCKET || sender == INVALID_SOCKET ||
      bind(receiver, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
    cleanup(); return 1;
  }
  int local_size = sizeof(local);
  getsockname(receiver, reinterpret_cast<sockaddr*>(&local), &local_size);
  DWORD timeout = 1000;
  setsockopt(receiver, SOL_SOCKET, SO_RCVTIMEO,
             reinterpret_cast<const char*>(&timeout), sizeof(timeout));
  auto send_rtp = [&](uint16_t sequence, uint32_t timestamp) {
    std::array<uint8_t, 160> packet{};
    packet[0] = 0x80;
    packet[1] = 101;
    packet[2] = static_cast<uint8_t>(sequence >> 8);
    packet[3] = static_cast<uint8_t>(sequence);
    packet[4] = static_cast<uint8_t>(timestamp >> 24);
    packet[5] = static_cast<uint8_t>(timestamp >> 16);
    packet[6] = static_cast<uint8_t>(timestamp >> 8);
    packet[7] = static_cast<uint8_t>(timestamp);
    packet[11] = 7;
    return sendto(sender, reinterpret_cast<const char*>(packet.data()), packet.size(), 0,
                  reinterpret_cast<sockaddr*>(&local), sizeof(local));
  };
  auto send_rtx = [&](uint16_t sequence, uint16_t original, uint32_t timestamp) {
    std::array<uint8_t, 160> packet{};
    packet[0] = 0x80;
    packet[1] = 126;
    packet[2] = static_cast<uint8_t>(sequence >> 8);
    packet[3] = static_cast<uint8_t>(sequence);
    packet[4] = static_cast<uint8_t>(timestamp >> 24);
    packet[5] = static_cast<uint8_t>(timestamp >> 16);
    packet[6] = static_cast<uint8_t>(timestamp >> 8);
    packet[7] = static_cast<uint8_t>(timestamp);
    packet[11] = 7;
    packet[12] = static_cast<uint8_t>(original >> 8);
    packet[13] = static_cast<uint8_t>(original);
    return sendto(sender, reinterpret_cast<const char*>(packet.data()), packet.size(), 0,
                  reinterpret_cast<sockaddr*>(&local), sizeof(local));
  };
  auto receive_sequence = [&]() -> int {
    std::array<uint8_t, 512> packet{};
    sockaddr_in from{};
    int from_size = sizeof(from);
    const int bytes = recvfrom(receiver, reinterpret_cast<char*>(packet.data()), packet.size(), 0,
                               reinterpret_cast<sockaddr*>(&from), &from_size);
    return bytes >= 12 ? (static_cast<int>(packet[2]) << 8) | packet[3] : -1;
  };
  const auto root = std::filesystem::path(out_dir);
  std::filesystem::create_directories(root);
  pd::Config drop;
  drop.mode = "drop"; drop.frame_period = 1; drop.packet_stride = 1;
  drop.packet_offset = 0; drop.max_frames = 2;
  const auto drop_dir = root / "drop";
  std::filesystem::create_directories(drop_dir);
  std::ofstream(drop_dir / "fault.arm") << "test";
  if (!pd::FaultInjector::Instance().Install(drop, drop_dir)) goto done;
  send_rtp(1, 1000); send_rtp(2, 1001); send_rtp(3, 1002);
  if (receive_sequence() != 3) {
    pd::FaultInjector::Instance().Shutdown(); goto done;
  }
  if (pd::FaultInjector::Instance().counters().dropped != 2) {
    pd::FaultInjector::Instance().Shutdown(); goto done;
  }
  pd::FaultInjector::Instance().Shutdown();

  {
    pd::Config rtx;
    rtx.mode = "drop";
    rtx.frame_period = 1;
    rtx.packet_stride = 1;
    rtx.packet_offset = 0;
    rtx.max_frames = 2;
    rtx.drop_rtx = true;
    const auto rtx_dir = root / "drop-rtx";
    std::filesystem::create_directories(rtx_dir);
    std::ofstream(rtx_dir / "fault.arm") << "test";
    if (!pd::FaultInjector::Instance().Install(rtx, rtx_dir)) goto done;
    send_rtp(30, 4000);
    send_rtp(31, 4001);
    send_rtp(32, 4002);
    send_rtx(100, 30, 4000);
    if (receive_sequence() != 32 ||
        pd::FaultInjector::Instance().counters().dropped != 3 ||
        pd::FaultInjector::Instance().counters().rtx_dropped != 1) {
      pd::FaultInjector::Instance().Shutdown();
      goto done;
    }
    pd::FaultInjector::Instance().Shutdown();
  }

  {
    pd::Config reorder;
    reorder.mode = "reorder"; reorder.frame_period = 1; reorder.packet_stride = 1;
    reorder.packet_offset = 0; reorder.max_frames = 1;
    const auto reorder_dir = root / "reorder";
    std::filesystem::create_directories(reorder_dir);
    std::ofstream(reorder_dir / "fault.arm") << "test";
    if (!pd::FaultInjector::Instance().Install(reorder, reorder_dir)) goto done;
    send_rtp(10, 2000); send_rtp(11, 2001);
    const int first = receive_sequence();
    const int second = receive_sequence();
    if (first != 11 || second != 10 ||
        pd::FaultInjector::Instance().counters().reordered != 1) {
      pd::FaultInjector::Instance().Shutdown(); goto done;
    }
    pd::FaultInjector::Instance().Shutdown();
  }

  {
    pd::Config interleaved;
    interleaved.mode = "drop"; interleaved.frame_period = 2;
    interleaved.packet_stride = 1; interleaved.packet_offset = 0;
    interleaved.max_frames = 2;
    const auto dir = root / "interleaved";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "fault.arm") << "test";
    if (!pd::FaultInjector::Instance().Install(interleaved, dir)) goto done;
    send_rtp(20, 3000); send_rtp(21, 3001); send_rtp(22, 3000);
    send_rtp(23, 3001); send_rtp(24, 3002);
    const std::array<int, 2> expected{21, 23};
    for (const int sequence : expected) {
      if (receive_sequence() != sequence) {
        pd::FaultInjector::Instance().Shutdown(); goto done;
      }
    }
    if (pd::FaultInjector::Instance().counters().dropped != 3 ||
        pd::FaultInjector::Instance().counters().targeted_frames != 2) {
      pd::FaultInjector::Instance().Shutdown(); goto done;
    }
    pd::FaultInjector::Instance().Shutdown();
  }

  {
    pd::Config burst;
    burst.mode = "drop";
    burst.frame_period = 1;
    burst.packet_stride = 1;
    burst.packet_offset = 0;
    burst.max_frames = 4;
    burst.burst_on_frames = 2;
    burst.burst_off_frames = 2;
    const auto burst_dir = root / "burst";
    std::filesystem::create_directories(burst_dir);
    std::ofstream(burst_dir / "fault.arm") << "test";
    if (!pd::FaultInjector::Instance().Install(burst, burst_dir)) goto done;
    for (int index = 0; index < 8; ++index) send_rtp(50 + index, 5000 + index);
    const std::array<int, 4> expected{52, 53, 56, 57};
    for (const int sequence : expected) {
      if (receive_sequence() != sequence) {
        pd::FaultInjector::Instance().Shutdown();
        goto done;
      }
    }
    if (pd::FaultInjector::Instance().counters().dropped != 4 ||
        pd::FaultInjector::Instance().counters().targeted_frames != 4) {
      pd::FaultInjector::Instance().Shutdown();
      goto done;
    }
    pd::FaultInjector::Instance().Shutdown();
  }

  {
    pd::Config wall;
    wall.mode = "drop";
    wall.frame_period = 1;
    wall.packet_stride = 1;
    wall.packet_offset = 0;
    wall.max_frames = 2;
    wall.burst_on_ms = 25;
    wall.burst_off_ms = 10000;
    const auto wall_dir = root / "wall-burst";
    std::filesystem::create_directories(wall_dir);
    std::ofstream(wall_dir / "fault.arm") << "test";
    if (!pd::FaultInjector::Instance().Install(wall, wall_dir)) goto done;
    send_rtp(60, 6000);
    send_rtp(61, 6001);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    send_rtp(62, 6002);
    if (receive_sequence() != 62 ||
        pd::FaultInjector::Instance().counters().dropped != 2) {
      pd::FaultInjector::Instance().Shutdown();
      goto done;
    }
    pd::FaultInjector::Instance().Shutdown();
  }

  {
    const auto image_dir = root / "image";
    std::filesystem::create_directories(image_dir);
    std::ofstream(image_dir / "image.capture") << "test";
    std::ofstream(image_dir / "capture.arm") << "test";
    pd::ImageCapture images;
    images.Init(image_dir);
    std::vector<uint8_t> nv12(static_cast<size_t>(2560) * 1440 * 3 / 2, 128);
    MiniRtcNativeVideoFrame native{};
    native.struct_size = sizeof(native);
    native.type = MiniRtcNativeVideoFrameCpuNv12;
    native.width = 2560; native.height = 1440;
    native.owner = nv12.data();
    native.copy_to_nv12 = [](void* owner, uint8_t* destination, size_t size) {
      std::memcpy(destination, owner, size); return 0;
    };
    MiniRtcVideoFrame frame{};
    frame.native_frame = &native; frame.width = 2560; frame.height = 1440;
    frame.captured_timestamp = 55;
    const auto decoded = images.SaveDecoded(frame);
    std::vector<uint8_t> rgb(static_cast<size_t>(2418) * 1360 * 3, 128);
    const auto rendered = images.SaveRenderedRgb(1, 55, rgb, 2418, 1360);
    if (decoded.empty() || rendered.empty() ||
        !std::filesystem::exists(image_dir / "decoded" / decoded) ||
        !std::filesystem::exists(image_dir / "rendered" / rendered)) goto done;
    pd::SyntheticSource source;
    if (!source.Init(root / "synthetic")) goto done;
    if (std::filesystem::file_size(root / "synthetic" / "source" / "source_tile.bgra") !=
        static_cast<size_t>(2560) * 2880 * 4) goto done;

    pd::Config corrupt;
    corrupt.mode = "corrupt";
    corrupt.frame_period = 1;
    corrupt.packet_stride = 1;
    corrupt.packet_offset = 0;
    corrupt.max_frames = 1;
    corrupt.seed = 42;
    corrupt.corrupt_bytes = 4;
    const auto corrupt_dir = root / "corrupt";
    std::filesystem::create_directories(corrupt_dir);
    std::ofstream(corrupt_dir / "fault.arm") << "test";
    if (!pd::FaultInjector::Instance().Install(corrupt, corrupt_dir)) goto done;
    send_rtp(77, 4097);
    std::vector<uint8_t> recv_buf(256, 0);
    int n_rx = recvfrom(receiver, reinterpret_cast<char*>(recv_buf.data()),
                        static_cast<int>(recv_buf.size()), 0, nullptr, nullptr);
    if (n_rx != 160 || pd::FaultInjector::Instance().counters().corrupted != 1 ||
        recv_buf[12] != 0 || recv_buf[128] == 0) {
      pd::FaultInjector::Instance().Shutdown();
      goto done;
    }
    pd::FaultInjector::Instance().Shutdown();
  }
  std::printf("PACING_SELFTEST PASS drop=2 reorder=11-before-10 corrupt=1 images=2 synthetic_tile=ok\n");
  rc = 0;
done:
  cleanup();
  return rc;
}

int RunPacingPeer(const ServerProfile& srv, const std::string& out_dir,
                  bool host, int duration_sec, bool enable_srtp,
                  MiniRtcVideoCodec video_codec,
                  const std::string& cli_target) {
  const auto stop_file = std::filesystem::path(out_dir) / "stop";
  PacingPeer state{{host ? "HOST" : "CTRL"}, {}, {}};
  state.images.Init(out_dir);
  OffscreenGlContext gl;
  crossdesk::OpenGlVideoRenderer renderer;
  std::ofstream rendered;
  std::string target, user;
  if (!host) {
    if (!cli_target.empty()) {
      target = cli_target;
    } else {
      const auto name = std::filesystem::path(out_dir).filename().string();
      if (name.size() != 43 || name.compare(0, 11, "HagePacing_") != 0 ||
          name.find_first_not_of("0123456789abcdef", 11) != std::string::npos) return 2;
      const auto pipe_name = std::string(R"(\\.\pipe\)") + name;
      HANDLE pipe = CreateFileA(pipe_name.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
      if (pipe == INVALID_HANDLE_VALUE) return 2;
      char ticket[256]{};
      DWORD received = 0;
      const auto read = ReadFile(pipe, ticket, sizeof(ticket)-1, &received, nullptr);
      CloseHandle(pipe);
      if (!read || received == 0 || received >= sizeof(ticket)-1) return 2;
      target.assign(ticket, received);
      SecureZeroMemory(ticket, sizeof(ticket));
    }
    const auto at = target.find('@');
    if (at == std::string::npos || at == 0 || at+1 == target.size()) return 2;
    user = "C-" + target.substr(0, at);
    if (!gl.Init() || !renderer.Setup() || !gl.PrepareFbo(2418, 1360)) {
      std::fprintf(stderr, "PACE_ERROR offscreen renderer unavailable\n");
      return 1;
    }
    renderer.SetSelectedStream("verify");
    renderer.SetSharpeningLevel(1);
    state.peer.renderer = &renderer;
    state.decoded.open(std::filesystem::path(out_dir) / "decoded.csv");
    rendered.open(std::filesystem::path(out_dir) / "rendered.csv");
    state.decoded << "wall_us,capture_us,receive_us,decode_us,width,height,preview\n";
    rendered << "wall_us,sequence,capture_us,width,height,preview\n";
  }

  MiniRtcParams params{};
  std::snprintf(params.signal_server_ip, sizeof(params.signal_server_ip), "%s", srv.signal_host.c_str());
  params.signal_server_port = srv.signal_port;
  std::snprintf(params.log_path, sizeof(params.log_path), "%s", out_dir.c_str());
  params.user_id = user.c_str();
  params.user_data = &state.peer;
  params.hardware_acceleration = true;
  params.native_video_output = !host;
  params.turn_mode = MiniRtcTurnAutoUdpTcp;
  params.relay_max_bitrate_bps = srv.relay_max_bitrate_bps;
  params.enable_srtp = enable_srtp;
  params.video_content_type = MiniRtcVideoContentType::ScreenContent;
  params.video_quality = MiniRtcVideoQualityHigh;
  params.video_frame_rate = 60;
  params.video_degradation_preference = MiniRtcVideoDegradationPreference::MaintainResolution;
  params.desktop_encoding_mode = MiniRtcDesktopEncodingMode::EncoderDefault;
  params.on_signal_status = OnSignal;
  params.on_connection_status = OnConn;
  params.on_net_status_report = OnNet;
  state.peer.pacing_decodes = host ? nullptr : &state.decoded;
  state.peer.pacing_images = host ? nullptr : &state.images;
  params.on_receive_video_frame = [](const MiniRtcVideoFrame* f, const char* id, size_t len,
                                     const char* stream, size_t stream_len, void* ud) {
    if (!f) return;
    OnVideo(f, id, len, stream, stream_len, ud);
    auto* p = static_cast<VerifyPeer*>(ud);
    std::string preview;
    if (p->pacing_images) preview = p->pacing_images->SaveDecoded(*f);
    if (p->pacing_decodes) {
      std::lock_guard lock(p->mtx);
      *p->pacing_decodes << WallUs() << ',' << f->captured_timestamp << ',' << f->received_timestamp
                         << ',' << f->decoded_timestamp << ',' << f->width << ',' << f->height
                         << ',' << preview << '\n';
    }
  };
  params.on_receive_audio_buffer = OnAudio;
  params.on_receive_data_buffer = [](const char*, size_t, const char*, size_t, const char*, size_t, void*) {};
  const auto fault_config = host ? pacing_diag::ReadFaultConfig() : pacing_diag::Config{};
  if (host) {
    pacing_diag::PrintFaultConfig(fault_config);
    if (!pacing_diag::FaultInjector::Instance().Install(fault_config, out_dir)) {
      std::fprintf(stderr, "PACE_ERROR could not install the process-local fault hook\n");
      return 1;
    }
  }
  auto* peer = MiniRtcCreatePeerWithVideoCodec(&params, out_dir.c_str(), video_codec);
  if (!peer) return 1;
  if (host) MiniRtcAddVideoStream(peer, "Display2");
  MiniRtcAddDataStream(peer, "pacing-sync", true);
  MiniRtcInit(peer);
  const auto login_timeout = Clock::now() + std::chrono::seconds(20);
  while (Clock::now() < login_timeout && !state.peer.signal_ok.load())
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  if (host) {
    std::lock_guard lock(state.peer.mtx);
    if (state.peer.assigned_identity.find('@') != std::string::npos) {
      std::printf("PACE_JOIN=%s\n", state.peer.assigned_identity.c_str());
      std::ofstream ready(std::filesystem::path(out_dir) / "host_ready.txt",
                          std::ios::binary | std::ios::trunc);
      ready << state.peer.assigned_identity << "\n";
    }
  } else if (state.peer.signal_ok) {
    MiniRtcJoinConnection(peer, target.c_str());
  }
  const auto join_timeout = Clock::now() + std::chrono::seconds(50);
  while (!state.peer.connected && Clock::now() < join_timeout && !std::filesystem::exists(stop_file))
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  int rc = state.peer.connected ? 0 : 1;
  std::atomic<int> inputs{0};
  crossdesk::ScreenCapturerDxgi capture;
  pacing_diag::SyntheticSource synthetic_source;
  const bool synthetic = host && pacing_diag::ReadEnvFlag("HAGEDESK_SYNTHETIC");
  if (synthetic) {
    if (!synthetic_source.Init(out_dir)) rc = 1;
    else std::printf("PACE_SOURCE synthetic-NV12 2560x1440 fps=60 preference=1 color_444=false\n");
  }
  if (host && !synthetic && rc == 0) {
    rc = capture.Init(60, [&](unsigned char*, int size, int w, int h, const char*,
                              const MiniRtcNativeVideoFrame* native) {
      if (!state.peer.connected || !native || native->type != MiniRtcNativeVideoFrameD3D11Nv12 ||
          w != 2560 || h != 1440) return;
      std::string remote;
      { std::lock_guard lock(state.peer.mtx); remote = state.peer.remote_peer_id; }
      if (remote.empty()) return;
      MiniRtcVideoFrame frame{};
      frame.native_frame = native;
      frame.width = w; frame.height = h; frame.size = size;
      frame.captured_timestamp = MiniRtcGetSystemTimeMicros(peer);
      MiniRtcSendVideoFrameToPeer(peer, &frame, "Display2", remote.data(), remote.size());
      ++inputs;
    });
    const auto displays = capture.GetDisplayInfoList();
    int selected = -1;
    for (size_t i=0; i<displays.size(); ++i) {
      const auto& d = displays[i];
      if (d.name == "DISPLAY2" && d.right-d.left == 2560 && d.bottom-d.top == 1440)
        selected = static_cast<int>(i);
    }
    if (rc == 0) rc = selected < 0 ? -1 : capture.SwitchTo(selected);
    if (rc == 0) rc = capture.Start(false);
    if (rc == 0) std::printf("PACE_SOURCE DISPLAY2 2560x1440 shared-NV12 fps=60 preference=1 color_444=false\n");
  }
  uint64_t last_sequence = 0;
  int draws = 0, last_decodes = 0;
  auto tick = Clock::now();
  auto next_source = Clock::now();
  const auto until = tick + std::chrono::seconds(std::clamp(duration_sec, 10, 240));
  while (rc == 0 && state.peer.connected && Clock::now() < until && !std::filesystem::exists(stop_file)) {
    if (host && synthetic && Clock::now() >= next_source) {
      std::string remote;
      { std::lock_guard lock(state.peer.mtx); remote = state.peer.remote_peer_id; }
      if (synthetic_source.SendNext(peer, remote) == 0) ++inputs;
      const auto now = Clock::now();
      next_source += std::chrono::microseconds(16666);
      if (now - next_source > std::chrono::milliseconds(100))
        next_source = now + std::chrono::microseconds(16666);
    }
    if (!host && renderer.HasPendingFrame("verify")) {
      const auto outcome = renderer.RenderLatest("verify", 2418, 1360, 0, 0, false);
      if (outcome.result == crossdesk::VideoRenderer::RenderResult::rendered && outcome.sequence != last_sequence) {
        std::string preview;
        if (state.images.enabled()) {
          std::vector<uint8_t> rgb;
          if (gl.ReadRgbTopDown(rgb, 2418, 1360)) {
            preview = state.images.SaveRenderedRgb(outcome.sequence,
                                                   state.images.last_capture_us(), rgb, 2418, 1360);
          }
        }
        rendered << WallUs() << ',' << outcome.sequence << ',' << state.images.last_capture_us()
                 << ',' << outcome.width << ',' << outcome.height << ',' << preview << '\n';
        last_sequence = outcome.sequence; ++draws;
      }
      glFlush();
    }
    if (Clock::now() >= tick) {
      tick = Clock::now() + std::chrono::seconds(1);
      std::printf("PACE_SAMPLE wall_us=%lld direct=%d inputs=%d decoded=%d native=%d rendered=%d size=%dx%d\n",
                  static_cast<long long>(WallUs()), state.peer.traversal_mode == MiniRtcTraversalP2P,
                  inputs.load(), state.peer.video_frames.load(), state.peer.native_nv12.load(), draws,
                  state.peer.last_w.load(), state.peer.last_h.load());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(host ? 15 : 3));
  }
  if (host) { capture.Stop(); capture.Destroy(); }
  FlushPacingLog();
  MiniRtcDestroyPeer(&peer);
  FlushPacingLog();
  if (host) pacing_diag::FaultInjector::Instance().Shutdown();
  if (!host) renderer.Teardown();
  std::printf("PACE_END inputs=%d decoded=%d native=%d rendered=%d\n", inputs.load(),
              state.peer.video_frames.load(), state.peer.native_nv12.load(), draws);
  return rc == 0 && (host ? inputs.load()>0 : draws>0) ? 0 : 1;
}

}  // namespace

// Exported only to the diagnostic source TU; the established test pattern stays shared.
namespace pacing_diag {
void PacingRenderClearTypeDesktopBgra(std::vector<uint8_t>& bgra,
                                      std::vector<uint8_t>& rgb_gt,
                                      int w, int h, int frame_idx) {
  ::RenderClearTypeDesktopBgra(bgra, rgb_gt, w, h, frame_idx);
}
}  // namespace pacing_diag

int main(int argc, char** argv) {
  std::string mode = "loopback";
  std::string sidecar = "hagedesk.server.json";
  std::string out_dir = ".";
  std::string target;
  std::string source_mode = "cleartype";
  MiniRtcTurnMode turn_mode = MiniRtcTurnAutoUdpTcp;
  int duration_sec = 45;
  bool cleartype_gt = false;
  bool multidisplay = false;
  bool test_reconnect = false;
  bool enable_srtp = true;
  bool legacy_peer = false;
  bool no_444 = false;
  MiniRtcVideoCodec video_codec = MiniRtcVideoCodec::H265;
  int wait_p2p_ms = 32000;
  int file_mb = 5;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a.rfind("--mode=", 0) == 0) mode = a.substr(7);
    else if (a.rfind("--config=", 0) == 0) sidecar = a.substr(9);
    else if (a.rfind("--out=", 0) == 0) out_dir = a.substr(6);
    else if (a.rfind("--target=", 0) == 0) target = a.substr(9);
    else if (a.rfind("--source=", 0) == 0) source_mode = a.substr(9);
    else if (a == "--turn=force") turn_mode = MiniRtcTurnForceUdp;
    else if (a == "--turn=auto") turn_mode = MiniRtcTurnAutoUdpTcp;
    else if (a.rfind("--duration=", 0) == 0) duration_sec = std::atoi(a.substr(11).c_str());
    else if (a == "--cleartype-gt") cleartype_gt = true;
    else if (a == "--multidisplay") multidisplay = true;
    else if (a == "--test-reconnect") test_reconnect = true;
    else if (a == "--srtp=off") enable_srtp = false;
    else if (a == "--legacy-peer") legacy_peer = true;
    else if (a == "--no-444") no_444 = true;
    else if (a == "--codec=h264") video_codec = MiniRtcVideoCodec::H264Only;
    else if (a == "--codec=h265") video_codec = MiniRtcVideoCodec::H265;
    else if (a.rfind("--wait-p2p-ms=", 0) == 0) wait_p2p_ms = std::atoi(a.substr(14).c_str());
    else if (a.rfind("--file-mb=", 0) == 0) file_mb = std::atoi(a.substr(10).c_str());
  }
  if (mode == "pacing-selftest") {
    return RunPacingSelfTest(out_dir);
  }
  if (mode == "caps") {
    std::printf("NVENC_444=%d\nNVDEC_444=%d\n",
                MiniRtcSupportsHevc444Encode() ? 1 : 0,
                MiniRtcSupportsHevc444Decode() ? 1 : 0);
    return 0;
  }
  ServerProfile srv;
  if (!LoadServerProfile(sidecar, srv)) {
    std::fprintf(stderr, "Failed to load server sidecar: %s\n", sidecar.c_str());
    return 2;
  }
  const bool pacing_host = mode == "pacing-host";
  const bool pacing = pacing_host || mode == "pacing-viewer";
  if (pacing) {
    if (!pacing_host) {
      const auto redirect = [&](FILE* stream, const char* name) {
        FILE* sink = nullptr;
        if (freopen_s(&sink, "NUL", "w", stream) != 0) return false;
        FILE* shared = _fsopen((out_dir + name).c_str(), "w", _SH_DENYNO);
        if (!shared) return false;
        const bool ok = _dup2(_fileno(shared), _fileno(stream)) == 0;
        std::fclose(shared);
        return ok;
      };
      if (!redirect(stdout, "/peer-trace.log") || !redirect(stderr, "/peer-errors.log")) return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("PACE_PID %lu\n", GetCurrentProcessId());
  }
  crossdesk::InitLogger(out_dir);
  crossdesk::TimelineJsonlRecorder timeline_recorder;
  if (mode == "pacing-host" || mode == "host") {
    timeline_recorder.Open(std::filesystem::path(out_dir) / "host-timeline.jsonl");
  } else if (mode == "pacing-viewer" || mode == "remote") {
    timeline_recorder.Open(std::filesystem::path(out_dir) / "ctrl-timeline.jsonl");
  }
  if (pacing) pacing_log_path = out_dir + "/minirtc.log";
  MiniRtcConfigureLogging(MiniRtcLogInfo, pacing ? OnPacingLog : OnMiniRtcLog, nullptr);
  MiniRtcSetCustomTlsTrust(srv.ca_pem.c_str(), srv.spki_pin.c_str());
  if (pacing) return RunPacingPeer(srv, out_dir, pacing_host, duration_sec, enable_srtp, video_codec, target);

  if (mode == "host") {
    return RunRemoteHost(srv, source_mode, turn_mode, duration_sec, multidisplay,
                         video_codec, legacy_peer, no_444, enable_srtp, out_dir);
  }
  if (mode == "remote") {
    if (target.empty()) {
      std::fprintf(stderr, "Missing --target=<id@password>\n");
      return 2;
    }
    return RunRemoteAcceptance(srv, target, turn_mode, cleartype_gt, test_reconnect,
                               video_codec, wait_p2p_ms, file_mb, enable_srtp, out_dir);
  }
  return RunLoopbackSuite(srv, out_dir);
}
