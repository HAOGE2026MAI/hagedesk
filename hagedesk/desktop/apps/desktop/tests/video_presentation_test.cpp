#include "rendering/video_presentation_size.h"
#include "rendering/video_geometry.h"

#include <iostream>
#include <string>

namespace {

using crossdesk::video_presentation::ColorMode;
using crossdesk::video_presentation::DecideNativeWindowSize;
using crossdesk::video_presentation::Fit;
using crossdesk::video_presentation::FormatPresentationStats;
using crossdesk::video_presentation::NativeSizeAction;
using crossdesk::video_presentation::NativeSizeDecision;
using crossdesk::video_presentation::NativeSizeReject;
using crossdesk::video_presentation::NativeWindowLogicalSize;
using crossdesk::video_presentation::PresentationStats;
using crossdesk::MapNativeVideoPoint;
using crossdesk::video_presentation::NativeViewportFor;
using crossdesk::video_presentation::Size;

int failures = 0;

void Check(bool condition, const char* what) {
  if (condition) return;
  std::cerr << "FAILED: " << what << '\n';
  ++failures;
}

void CheckSize(const Size& actual, const Size& expected, const char* what) {
  if (actual == expected) return;
  std::cerr << "FAILED: " << what << " (got " << actual.width << 'x'
            << actual.height << ", expected " << expected.width << 'x'
            << expected.height << ")\n";
  ++failures;
}

void CheckDecision(const NativeSizeDecision& actual, NativeSizeAction action,
                   NativeSizeReject reject, int client_width, int client_height,
                   const char* what, bool pannable = false) {
  const bool ok = actual.action == action && actual.reject == reject &&
                  actual.pannable == pannable &&
                  (action == NativeSizeAction::kReject ||
                   (actual.client_width == client_width &&
                    actual.client_height == client_height && actual.exact));
  if (ok) return;
  std::cerr << "FAILED: " << what << " (action="
            << static_cast<int>(actual.action) << ", reject="
            << static_cast<int>(actual.reject) << ", client="
            << actual.client_width << 'x' << actual.client_height
            << ", exact=" << actual.exact << ")\n";
  ++failures;
}

}  // namespace

int main() {
  // Aspect fit describes the display rectangle and may upscale.
  CheckSize(Fit(2560, 1440, 2560, 1440), {2560, 1440}, "Fit exact");
  CheckSize(Fit(1920, 1080, 1280, 1280), {1280, 720}, "Fit width-limited");
  CheckSize(Fit(1920, 1080, 1920, 1040), {1849, 1040}, "Fit height-limited");
  CheckSize(Fit(960, 540, 1920, 1080), {1920, 1080}, "Fit upscales");
  CheckSize(Fit(0, 1080, 1920, 1080), {}, "Fit rejects invalid source");

  CheckSize(NativeWindowLogicalSize(2560, 1440, 40.0f, 1.25f), {2048, 1192},
            "logical size at 125%");
  CheckSize(NativeWindowLogicalSize(1919, 1079, 40.0f, 1.5f), {1279, 759},
            "logical size rounds fractional DPI");
  CheckSize(NativeWindowLogicalSize(2560, 1440, 40.0f, 0.0f), {},
            "logical size rejects invalid scale");
  CheckSize(NativeWindowLogicalSize(2560, 1440, -1.0f, 1.0f), {},
            "logical size rejects negative inset");

  // Windowed exact: 1280x720 plus a 50px titlebar at 125% = 770px client.
  CheckDecision(DecideNativeWindowSize(1280, 720, 40.0f, 1.25f, 1920, 1080,
                                       1920, 1080, 800, 500),
                NativeSizeAction::kWindowed, NativeSizeReject::kNone, 1280, 770,
                "windowed exact at 125%");

  // 2560x1440 cannot fit the 1400px usable height but matches the display.
  CheckDecision(DecideNativeWindowSize(2560, 1440, 40.0f, 1.0f, 2560, 1400,
                                       2560, 1440, 640, 400),
                NativeSizeAction::kFullscreen, NativeSizeReject::kNone, 0, 0,
                "fullscreen exact when the source matches the display");

  // 1680x1050 would be enlarged in fullscreen; keep 1:1 in a pannable window.
  CheckDecision(DecideNativeWindowSize(1680, 1050, 40.0f, 1.0f, 1920, 1040,
                                       1920, 1080, 640, 400),
                NativeSizeAction::kWindowed, NativeSizeReject::kNone, 1680, 1040,
                "usable-height crop stays native", true);

  CheckDecision(DecideNativeWindowSize(3840, 2160, 40.0f, 1.0f, 1920, 1040,
                                       1920, 1080, 640, 400),
                NativeSizeAction::kWindowed, NativeSizeReject::kNone, 1920, 1040,
                "large source uses a pannable native window", true);

  CheckDecision(DecideNativeWindowSize(512, 288, 40.0f, 2.0f, 1920, 1080, 1920,
                                       1080, 1280, 800),
                NativeSizeAction::kReject,
                NativeSizeReject::kBelowMinimumWindow, 0, 0,
                "source below the window minimum is rejected");

  CheckDecision(DecideNativeWindowSize(1280, 720, 40.0f, 1.0f, 0, 0, 0, 0, 640,
                                       400),
                NativeSizeAction::kReject,
                NativeSizeReject::kDisplayUnavailable, 0, 0,
                "missing display bounds are rejected");

  // A source smaller than the minimum can still be exact in fullscreen when it
  // matches a display dimension.
  CheckDecision(DecideNativeWindowSize(640, 360, 40.0f, 2.0f, 640, 300, 640, 360,
                                       1280, 800),
                NativeSizeAction::kFullscreen, NativeSizeReject::kNone, 0, 0,
                "tiny source exact in fullscreen");

  const auto centered = NativeViewportFor(3840, 2160, 1920, 1000, 40);
  Check(centered.cropped && centered.width == 1920 && centered.height == 1000 &&
            centered.x == 0 && centered.y == 40 &&
            centered.source_x == 960 && centered.source_y == 580,
        "large native source starts with a centered crop");
  const auto bottom_right = NativeViewportFor(3840, 2160, 1920, 1000, 40,
                                               10000, 10000);
  Check(bottom_right.source_x == 1920 && bottom_right.source_y == 1160,
        "native pan clamps to the bottom-right source origin");
  const auto top_left = NativeViewportFor(3840, 2160, 1920, 1000, 40,
                                           -10000, -10000);
  Check(top_left.source_x == 0 && top_left.source_y == 0,
        "native pan clamps to the top-left source origin");
  const auto small = NativeViewportFor(1280, 720, 1920, 1000, 40, 500, 500);
  Check(!small.cropped && small.x == 320 && small.y == 180 &&
            small.source_x == 0 && small.source_y == 0,
        "small native source is centered without panning");

  const auto mapped_center = MapNativeVideoPoint(
      960, 500, 1920, 1000, 3840, 2160, 0, 0);
  Check(mapped_center && std::abs(mapped_center->x - .5f) < .00001f &&
            std::abs(mapped_center->y - .5f) < .00001f,
        "centered native crop maps to the full source center");
  const auto mapped_corner = MapNativeVideoPoint(
      0, 0, 1920, 1000, 3840, 2160, 10000, 10000);
  Check(mapped_corner && std::abs(mapped_corner->x - .5f) < .00001f &&
            std::abs(mapped_corner->y - 1160.0f / 2160) < .00001f,
        "panned input includes the crop origin");
  Check(!MapNativeVideoPoint(1920, 500, 1920, 1000, 3840, 2160, 0, 0),
        "native input rejects the exclusive right edge");
  const auto mapped_hidpi = MapNativeVideoPoint(
      640, 500, 1280, 1000, 3840, 2160, 0, 0, 1.5f);
  Check(mapped_hidpi && std::abs(mapped_hidpi->x - .5f) < .00001f &&
            std::abs(mapped_hidpi->y - .5f) < .00001f,
        "native input maps logical coordinates through the 150% DPI scale");

  PresentationStats exact;
  exact.source_width = 1920;
  exact.source_height = 1080;
  exact.display_width = 1920;
  exact.display_height = 1080;
  exact.color = ColorMode::k420;
  Check(FormatPresentationStats(exact) == "1920x1080 \xc2\xb7 1:1 \xc2\xb7 4:2:0",
        "exact stats use an explicit 1:1 marker");

  PresentationStats inexact;
  inexact.source_width = 1920;
  inexact.source_height = 1080;
  inexact.display_width = 1919;
  inexact.display_height = 1079;
  inexact.color = ColorMode::kUnknown;
  Check(FormatPresentationStats(inexact) == "1920x1080 -> 1919x1079 (99.90%)",
        "inexact stats show exact pixels and truncate the percentage");

  PresentationStats cropped;
  cropped.source_width = 3840;
  cropped.source_height = 2160;
  cropped.display_width = 1920;
  cropped.display_height = 1000;
  cropped.native_pixels = true;
  cropped.cropped = true;
  cropped.color = ColorMode::k420;
  Check(FormatPresentationStats(cropped) ==
            "3840x2160 \xc2\xb7 viewport 1920x1000 \xc2\xb7 1:1 crop \xc2\xb7 4:2:0",
        "cropped native stats distinguish viewport size from scaling");

  PresentationStats near_exact;
  near_exact.source_width = 100000;
  near_exact.source_height = 100000;
  near_exact.display_width = 99999;
  near_exact.display_height = 99999;
  const std::string near_text = FormatPresentationStats(near_exact);
  Check(near_text.find("1:1") == std::string::npos,
        "99.999% must not claim 1:1");
  Check(near_text.find("99.99%") != std::string::npos,
        "99.999% truncates below 100.00%");

  PresentationStats exact_444 = exact;
  exact_444.color = ColorMode::k444;
  Check(FormatPresentationStats(exact_444) ==
            "1920x1080 \xc2\xb7 1:1 \xc2\xb7 4:4:4",
        "confirmed 4:4:4 is reported");

  PresentationStats unknown_color = exact;
  unknown_color.color = ColorMode::kUnknown;
  Check(FormatPresentationStats(unknown_color) == "1920x1080 \xc2\xb7 1:1",
        "unknown color is omitted");

  Check(FormatPresentationStats(PresentationStats{}).empty(),
        "invalid stats are empty");

  // Degradation policy labels (Chinese & English) and omitted when unconfirmed.
  {
    using crossdesk::video_presentation::DegradationPolicy;
    using crossdesk::video_presentation::FormatVideoSettingsFeedback;
    using crossdesk::video_presentation::PolicyFromPreference;
    using crossdesk::video_presentation::SettingsFeedback;

    Check(PolicyFromPreference(0) == DegradationPolicy::kFrameRate &&
              PolicyFromPreference(1) == DegradationPolicy::kResolution &&
              PolicyFromPreference(2) == DegradationPolicy::kBalanced &&
              PolicyFromPreference(99) == DegradationPolicy::kUnknown,
          "PolicyFromPreference maps known values and rejects unknown");

    PresentationStats with_res = inexact;
    with_res.color = ColorMode::k420;
    with_res.policy = DegradationPolicy::kResolution;
    with_res.zh_labels = true;
    Check(FormatPresentationStats(with_res) ==
              "1920x1080 -> 1919x1079 (99.90%) \xc2\xb7 4:2:0 \xc2\xb7 \xe4\xbf\x9d\xe5\x88\x86\xe8\xbe\xa8\xe7\x8e\x87",
          "Chinese resolution policy appears in presentation stats");

    PresentationStats with_bal = exact;
    with_bal.policy = DegradationPolicy::kBalanced;
    with_bal.zh_labels = false;
    Check(FormatPresentationStats(with_bal) ==
              "1920x1080 \xc2\xb7 1:1 \xc2\xb7 4:2:0 \xc2\xb7 Balanced",
          "English balanced policy appears in presentation stats");

    PresentationStats with_fps = exact;
    with_fps.policy = DegradationPolicy::kFrameRate;
    with_fps.zh_labels = true;
    Check(FormatPresentationStats(with_fps) ==
              "1920x1080 \xc2\xb7 1:1 \xc2\xb7 4:2:0 \xc2\xb7 \xe4\xbf\x9d\xe6\xb5\x81\xe7\x95\x85",
          "Chinese frame-rate policy appears in presentation stats");

    SettingsFeedback fb_444{};
    fb_444.failed = true;
    fb_444.fallback_reason = 1;
    fb_444.actual_width = 2560;
    fb_444.actual_height = 1440;
    fb_444.actual_color = ColorMode::k420;
    fb_444.zh_labels = true;
    const auto fb_444_text = FormatVideoSettingsFeedback(fb_444);
    Check(fb_444_text.find("4:4:4") != std::string::npos &&
              fb_444_text.find("2560x1440 4:2:0") != std::string::npos,
          "4:4:4 fallback feedback includes reason and actual first-frame format");

    SettingsFeedback fb_route{};
    fb_route.change_cause = 2;
    fb_route.actual_width = 1920;
    fb_route.actual_height = 1080;
    fb_route.actual_color = ColorMode::k420;
    fb_route.zh_labels = false;
    Check(FormatVideoSettingsFeedback(fb_route) ==
              "Route changed: actual 1920x1080 4:2:0",
          "Route change feedback reports cause and observed output");

    SettingsFeedback fb_bw{};
    fb_bw.change_cause = 3;
    fb_bw.actual_width = 1280;
    fb_bw.actual_height = 720;
    fb_bw.actual_color = ColorMode::k420;
    fb_bw.zh_labels = true;
    Check(FormatVideoSettingsFeedback(fb_bw).find("\xe5\xb8\xa6\xe5\xae\xbd\xe9\x99\x8d\xe6\xa1\xa3") != std::string::npos,
          "Bandwidth downgrade cause formats in Chinese");

    SettingsFeedback fb_rec{};
    fb_rec.change_cause = 4;
    fb_rec.actual_width = 1280;
    fb_rec.actual_height = 720;
    fb_rec.actual_color = ColorMode::k420;
    fb_rec.zh_labels = true;
    Check(FormatVideoSettingsFeedback(fb_rec).find("\xe6\x81\xa2\xe5\xa4\x8d\xe4\xb8\xb4\xe6\x97\xb6\xe9\x99\x8d\xe6\xa1\xa3") != std::string::npos,
          "Recovery downgrade cause formats in Chinese");
  }

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  std::cout << "video_presentation_test: ALL PASSED\n";
  return 0;
}
