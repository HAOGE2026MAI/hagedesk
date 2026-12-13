#ifndef CROSSDESK_GUI_VIDEO_PRESENTATION_SIZE_H_
#define CROSSDESK_GUI_VIDEO_PRESENTATION_SIZE_H_

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <string>

namespace crossdesk::video_presentation {

struct Size {
  int width = 0;
  int height = 0;
  constexpr bool operator==(const Size& other) const {
    return width == other.width && height == other.height;
  }
};

// Aspect-preserving fit of a source frame into a display area. This helper
// describes the final on-screen rectangle, so it may enlarge a source that is
// smaller than the area. It is not suitable for allocating render buffers.
constexpr Size Fit(int source_width, int source_height,
                   int target_width, int target_height) {
  if (source_width <= 0 || source_height <= 0 ||
      target_width <= 0 || target_height <= 0) return {};
  const double source_aspect = static_cast<double>(source_width) / source_height;
  const double target_aspect = static_cast<double>(target_width) / target_height;
  if (source_aspect > target_aspect) {
    return {target_width,
            std::max(1, static_cast<int>(target_width / source_aspect + 0.5))};
  }
  return {std::max(1, static_cast<int>(target_height * source_aspect + 0.5)),
          target_height};
}

// Converts a physical client size into the logical size Slint expects. The top
// inset is logical and is added after the physical-pixel conversion. Production
// code should prefer window().set_size(PhysicalSize) and use this only when a
// logical size is genuinely required (tests or platform-only APIs).
inline Size NativeWindowLogicalSize(int source_width, int source_height,
                                    float top_inset, float scale_factor) {
  if (source_width <= 0 || source_height <= 0 || scale_factor <= 0 ||
      top_inset < 0) return {};
  return {std::max(1, static_cast<int>(std::lround(source_width / scale_factor))),
          std::max(1, static_cast<int>(std::lround(source_height / scale_factor + top_inset)))};
}

enum class NativeSizeAction {
  kWindowed,
  kFullscreen,
  kReject,
};

enum class NativeSizeReject {
  kNone,
  kNoFrame,
  kDisplayUnavailable,
  kDisplayTooSmall,
  kWouldUpscale,
  kBelowMinimumWindow,
};

// Pure decision for "original pixels 1:1". All sizes in this decision are
// physical pixels except the explicit *_logical top inset and scale factor.
// kWindowed means the caller should set a physical client size of
// client_width x client_height. kFullscreen is returned only when the
// fullscreen fit is exactly 1:1. Rejections must not be presented as 1:1.
struct NativeSizeDecision {
  NativeSizeAction action = NativeSizeAction::kReject;
  NativeSizeReject reject = NativeSizeReject::kNoFrame;
  int client_width = 0;
  int client_height = 0;
  bool exact = false;
  bool pannable = false;
};

inline NativeSizeDecision DecideNativeWindowSize(
    int source_width, int source_height, int windowed_top_inset_logical,
    float scale_factor, int usable_width_px, int usable_height_px,
    int display_width_px, int display_height_px,
    int minimum_client_width_px, int minimum_client_height_px) {
  NativeSizeDecision decision;
  if (source_width <= 0 || source_height <= 0) {
    decision.reject = NativeSizeReject::kNoFrame;
    return decision;
  }
  if (usable_width_px <= 0 || usable_height_px <= 0 ||
      display_width_px <= 0 || display_height_px <= 0 ||
      !(scale_factor > 0)) {
    decision.reject = NativeSizeReject::kDisplayUnavailable;
    return decision;
  }

  const int top_px = std::max(
      0, static_cast<int>(std::lround(windowed_top_inset_logical * scale_factor)));
  const int client_width = source_width;
  const int client_height = source_height + top_px;
  const Size fullscreen = Fit(source_width, source_height, display_width_px,
                              display_height_px);
  const bool fullscreen_exact =
      fullscreen.width == source_width && fullscreen.height == source_height;

  if (client_width <= usable_width_px && client_height <= usable_height_px) {
    if (client_width >= minimum_client_width_px &&
        client_height >= minimum_client_height_px) {
      decision.action = NativeSizeAction::kWindowed;
      decision.reject = NativeSizeReject::kNone;
      decision.client_width = client_width;
      decision.client_height = client_height;
      decision.exact = true;
      return decision;
    }
    // A too-small source cannot shrink below Slint's window minimum. It can
    // still be exact in fullscreen when it matches one display dimension.
    if (fullscreen_exact) {
      decision.action = NativeSizeAction::kFullscreen;
      decision.reject = NativeSizeReject::kNone;
      decision.exact = true;
      return decision;
    }
    decision.reject = NativeSizeReject::kBelowMinimumWindow;
    return decision;
  }

  if (!fullscreen_exact) {
    if (minimum_client_width_px > usable_width_px ||
        minimum_client_height_px > usable_height_px) {
      decision.reject = NativeSizeReject::kDisplayTooSmall;
      return decision;
    }
    decision.action = NativeSizeAction::kWindowed;
    decision.reject = NativeSizeReject::kNone;
    decision.client_width = std::clamp(source_width, minimum_client_width_px,
                                       usable_width_px);
    decision.client_height = std::clamp(client_height, minimum_client_height_px,
                                        usable_height_px);
    decision.exact = true;
    decision.pannable = true;
    return decision;
  }
  decision.action = NativeSizeAction::kFullscreen;
  decision.reject = NativeSizeReject::kNone;
  decision.exact = true;
  return decision;
}

// A native-pixel viewport can crop an oversized source without scaling. Pan
// offsets are relative to the centered crop and are clamped to valid origins.
struct NativeViewport {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  int source_x = 0;
  int source_y = 0;
  int crop_width = 0;
  int crop_height = 0;
  bool cropped = false;
};

inline NativeViewport NativeViewportFor(
    int source_width, int source_height, int content_width, int content_height,
    int content_top, int pan_offset_x = 0, int pan_offset_y = 0) {
  NativeViewport viewport;
  if (source_width <= 0 || source_height <= 0 || content_width <= 0 ||
      content_height <= 0 || content_top < 0) return viewport;
  viewport.crop_width = std::min(source_width, content_width);
  viewport.crop_height = std::min(source_height, content_height);
  viewport.width = viewport.crop_width;
  viewport.height = viewport.crop_height;
  viewport.x = (content_width - viewport.width) / 2;
  viewport.y = content_top + (content_height - viewport.height) / 2;
  const int max_x = source_width - viewport.crop_width;
  const int max_y = source_height - viewport.crop_height;
  viewport.source_x = std::clamp(max_x / 2 + pan_offset_x, 0, max_x);
  viewport.source_y = std::clamp(max_y / 2 + pan_offset_y, 0, max_y);
  viewport.cropped = viewport.crop_width < source_width ||
                     viewport.crop_height < source_height;
  return viewport;
}

enum class ColorMode {
  kUnknown,
  k420,
  k444,
};

enum class DegradationPolicy {
  kUnknown,
  kFrameRate,   // preference == 0
  kResolution,  // preference == 1
  kBalanced,    // preference == 2
};

inline DegradationPolicy PolicyFromPreference(int preference) {
  switch (preference) {
    case 0:
      return DegradationPolicy::kFrameRate;
    case 1:
      return DegradationPolicy::kResolution;
    case 2:
      return DegradationPolicy::kBalanced;
    default:
      return DegradationPolicy::kUnknown;
  }
}

struct PresentationStats {
  int source_width = 0;
  int source_height = 0;
  int display_width = 0;
  int display_height = 0;
  ColorMode color = ColorMode::kUnknown;
  bool native_pixels = false;
  bool cropped = false;
  DegradationPolicy policy = DegradationPolicy::kUnknown;
  bool zh_labels = false;
};

// Exact pixel dimensions are always shown. "1:1" is emitted only when the
// display rectangle equals the source. Percentages are truncated (not rounded)
// to two decimals so a non-1:1 result can never print 100.00%.
inline std::string FormatPresentationStats(const PresentationStats& stats) {
  if (stats.source_width <= 0 || stats.source_height <= 0 ||
      stats.display_width <= 0 || stats.display_height <= 0) {
    return {};
  }
  std::ostringstream text;
  text << stats.source_width << 'x' << stats.source_height;
  const bool exact = stats.display_width == stats.source_width &&
                     stats.display_height == stats.source_height;
  if (exact) {
    text << " \xc2\xb7 1:1";
  } else if (stats.native_pixels && stats.cropped) {
    text << " \xc2\xb7 viewport " << stats.display_width << 'x'
         << stats.display_height << " \xc2\xb7 1:1 crop";
  } else {
    const double ratio =
        std::min(static_cast<double>(stats.display_width) / stats.source_width,
                 static_cast<double>(stats.display_height) / stats.source_height) *
        100.0;
    const long long hundredths =
        static_cast<long long>(std::floor(std::max(0.0, ratio) * 100.0));
    text << " -> " << stats.display_width << 'x' << stats.display_height
         << " (" << (hundredths / 100) << '.' << std::setw(2)
         << std::setfill('0') << (hundredths % 100) << "%)";
  }
  if (stats.color == ColorMode::k444) {
    text << " \xc2\xb7 4:4:4";
  } else if (stats.color == ColorMode::k420) {
    text << " \xc2\xb7 4:2:0";
  }
  switch (stats.policy) {
    case DegradationPolicy::kFrameRate:
      text << (stats.zh_labels ? " \xc2\xb7 \xe4\xbf\x9d\xe6\xb5\x81\xe7\x95\x85"
                               : " \xc2\xb7 Frame rate");
      break;
    case DegradationPolicy::kResolution:
      text << (stats.zh_labels ? " \xc2\xb7 \xe4\xbf\x9d\xe5\x88\x86\xe8\xbe\xa8\xe7\x8e\x87"
                               : " \xc2\xb7 Resolution");
      break;
    case DegradationPolicy::kBalanced:
      text << (stats.zh_labels ? " \xc2\xb7 \xe5\x9d\x87\xe8\xa1\xa1"
                               : " \xc2\xb7 Balanced");
      break;
    case DegradationPolicy::kUnknown:
    default:
      break;
  }
  return text.str();
}

struct SettingsFeedback {
  bool waiting_for_reply = false;
  bool failed = false;
  bool ack_received = false;
  bool first_frame_confirmed = false;
  int fallback_reason = 0;  // VideoSettingsFallbackReason
  int change_cause = 0;     // VideoSettingsChangeCause
  int actual_width = 0;
  int actual_height = 0;
  ColorMode actual_color = ColorMode::kUnknown;
  bool zh_labels = false;
};

inline std::string FormatVideoSettingsFeedback(const SettingsFeedback& s) {
  auto format_actual = [&]() -> std::string {
    if (s.actual_width <= 0 || s.actual_height <= 0) return {};
    std::ostringstream out;
    out << s.actual_width << 'x' << s.actual_height;
    if (s.actual_color == ColorMode::k444) out << " 4:4:4";
    else if (s.actual_color == ColorMode::k420) out << " 4:2:0";
    return out.str();
  };

  if (s.failed || s.fallback_reason != 0) {
    std::string reason;
    switch (s.fallback_reason) {
      case 1:  // kColor444Unsupported
        reason = s.zh_labels
            ? "\xe5\xaf\xb9\xe7\xab\xaf\xe4\xb8\x8d\xe6\x94\xaf\xe6\x8c\x81 4:4:4\xef\xbc\x8c\xe5\xb7\xb2\xe5\x9b\x9e\xe9\x80\x80 4:2:0"
            : "Peer does not support 4:4:4; fell back to 4:2:0";
        break;
      case 2:  // kHighFrameRateUnsupported
        reason = s.zh_labels
            ? "\xe5\xaf\xb9\xe7\xab\xaf\xe4\xb8\x8d\xe6\x94\xaf\xe6\x8c\x81\xe9\xab\x98\xe5\xb8\xa7\xe7\x8e\x87\xef\xbc\x8c\xe5\xb7\xb2\xe5\x9b\x9e\xe9\x80\x80 60fps"
            : "Peer does not support high FPS; fell back to 60fps";
        break;
      case 3:  // kEncoderReconfigFailed
        reason = s.zh_labels
            ? "\xe7\xbc\x96\xe7\xa0\x81\xe5\x99\xa8\xe9\x87\x8d\xe9\x85\x8d\xe5\xa4\xb1\xe8\xb4\xa5\xef\xbc\x8c\xe5\xb7\xb2\xe4\xbf\x9d\xe6\x8c\x81\xe5\x8e\x9f\xe8\xae\xbe\xe7\xbd\xae"
            : "Encoder reconfiguration failed; kept previous settings";
        break;
      case 4:  // kCodecNotHevc
        reason = s.zh_labels
            ? "\xe5\xbd\x93\xe5\x89\x8d\xe9\x9d\x9e H.265 \xe7\xbc\x96\xe7\xa0\x81\xef\xbc\x8c\xe5\xb7\xb2\xe5\x9b\x9e\xe9\x80\x80 4:2:0"
            : "Current codec is not H.265; fell back to 4:2:0";
        break;
      case 5:  // kPeerLegacy
        reason = s.zh_labels
            ? "\xe8\x80\x81\xe7\x89\x88\xe6\x9c\xac\xe5\xaf\xb9\xe7\xab\xaf\xe4\xb8\x8d\xe6\x94\xaf\xe6\x8c\x81\xe6\xad\xa4\xe9\xa1\xb9\xe8\xae\xbe\xe7\xbd\xae\xef\xbc\x8c\xe6\xb2\xbf\xe7\x94\xa8\xe5\x8e\x9f\xe8\xa1\x8c\xe4\xb8\xba"
            : "Legacy peer does not support this setting; kept default behavior";
        break;
      default:
        reason = s.zh_labels
            ? "\xe8\xb0\x83\xe6\x95\xb4\xe5\xa4\xb1\xe8\xb4\xa5\xef\xbc\x8c\xe8\xaf\xb7\xe9\x87\x8d\xe8\xaf\x95\xe3\x80\x82"
            : "Failed to apply settings. Please try again.";
        break;
    }
    const auto actual = format_actual();
    if (!actual.empty()) {
      reason += s.zh_labels ? " (\xe5\xae\x9e\xe9\x99\x85: " : " (actual: ";
      reason += actual + ")";
    }
    return reason;
  }

  if (s.waiting_for_reply) {
    return s.zh_labels ? "\xe6\xad\xa3\xe5\x9c\xa8\xe5\xba\x94\xe7\x94\xa8\xe2\x80\xa6" : "Applying...";
  }

  if (s.change_cause != 0) {
    std::string cause;
    switch (s.change_cause) {
      case 1:  // kDisplaySwitch
        cause = s.zh_labels ? "\xe6\x8d\xa2\xe5\xb1\x8f" : "Display switched";
        break;
      case 2:  // kRouteChange
        cause = s.zh_labels ? "\xe6\x8d\xa2\xe8\xb7\xaf" : "Route changed";
        break;
      case 3:  // kBandwidthDowngrade
        cause = s.zh_labels ? "\xe5\xb8\xa6\xe5\xae\xbd\xe9\x99\x8d\xe6\xa1\xa3" : "Bandwidth downgrade";
        break;
      case 4:  // kRecoveryDowngrade
        cause = s.zh_labels ? "\xe6\x81\xa2\xe5\xa4\x8d\xe4\xb8\xb4\xe6\x97\xb6\xe9\x99\x8d\xe6\xa1\xa3" : "Recovery downgrade";
        break;
      default:
        break;
    }
    if (!cause.empty()) {
      const auto actual = format_actual();
      if (!actual.empty()) {
        cause += s.zh_labels ? "\xef\xbc\x9a\xe5\xae\x9e\xe9\x99\x85 " : ": actual ";
        cause += actual;
      }
      return cause;
    }
  }

  return {};
}

}  // namespace crossdesk::video_presentation

#endif
