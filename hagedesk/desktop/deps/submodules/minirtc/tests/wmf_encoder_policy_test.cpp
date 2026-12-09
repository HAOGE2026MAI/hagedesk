#include <iostream>
#include <string>

#include "wmf_encoder_burst_control.h"

#undef NDEBUG
#include <cassert>

namespace {

using minirtc::WmfScreenQualityPolicy;

void TestBufferControlPolicy() {
  // NVIDIA H.264 leaves HRD sizing to the driver unless explicitly overridden.
  assert(!WmfScreenQualityPolicy::ShouldUseOptionalBufferControl(
      /*configure_buffer=*/true, /*buffer_duration_ms=*/300,
      /*screen_content=*/true, /*quick_sync_desktop=*/false,
      /*is_nvidia_mft=*/true, /*is_h265=*/false, /*is_h264=*/true,
      /*explicit_buffer_env=*/false));
  assert(WmfScreenQualityPolicy::ShouldUseOptionalBufferControl(
      /*configure_buffer=*/true, /*buffer_duration_ms=*/300,
      /*screen_content=*/true, /*quick_sync_desktop=*/false,
      /*is_nvidia_mft=*/true, /*is_h265=*/false, /*is_h264=*/true,
      /*explicit_buffer_env=*/true));

  // HEVC and Intel Quick Sync desktop remain driver-sized by default.
  assert(!WmfScreenQualityPolicy::ShouldUseOptionalBufferControl(
      true, 300, true, false, false, true, false, false));
  assert(!WmfScreenQualityPolicy::ShouldUseOptionalBufferControl(
      true, 300, true, true, false, false, true, false));

  // AMD H.264 screen content still permits optional buffer control.
  assert(WmfScreenQualityPolicy::ShouldUseOptionalBufferControl(
      true, 300, true, false, false, false, true, false));
  // Explicit 0 ms or non-screen disables optional buffer control.
  assert(!WmfScreenQualityPolicy::ShouldUseOptionalBufferControl(
      true, 0, true, false, false, false, true, true));
  assert(!WmfScreenQualityPolicy::ShouldUseOptionalBufferControl(
      true, 300, false, false, false, false, true, true));
}

void TestQualityVsSpeedPolicy() {
  // Intel Quick Sync desktop preserves existing 100 / 50 / 0 mapping.
  assert(WmfScreenQualityPolicy::SelectQualityVsSpeed(true, true, true, 1) == 100);
  assert(WmfScreenQualityPolicy::SelectQualityVsSpeed(true, true, true, 2) == 50);
  assert(WmfScreenQualityPolicy::SelectQualityVsSpeed(true, true, true, 0) == 0);

  // Non-Intel desktop escapes QualityVsSpeed=0 in MaintainResolution/Balanced.
  assert(WmfScreenQualityPolicy::SelectQualityVsSpeed(true, true, false, 1) == 50);
  assert(WmfScreenQualityPolicy::SelectQualityVsSpeed(true, true, false, 2) == 33);
  assert(WmfScreenQualityPolicy::SelectQualityVsSpeed(true, true, false, 0) == 0);

  // Fallback retry without tuning or non-screen content keeps 0.
  assert(WmfScreenQualityPolicy::SelectQualityVsSpeed(false, true, false, 1) == 0);
  assert(WmfScreenQualityPolicy::SelectQualityVsSpeed(true, false, false, 1) == 0);
}

void TestH264ProfilePolicy() {
  const auto profiles = WmfScreenQualityPolicy::H264ProfileCandidates();
  assert(profiles[0] == WmfScreenQualityPolicy::kH264ProfileHigh);
  assert(profiles[1] == WmfScreenQualityPolicy::kH264ProfileMain);
  assert(profiles[2] == WmfScreenQualityPolicy::kH264ProfileBase);

  assert(WmfScreenQualityPolicy::ShouldEnableH264Cabac(
      WmfScreenQualityPolicy::kH264ProfileHigh));
  assert(WmfScreenQualityPolicy::ShouldEnableH264Cabac(
      WmfScreenQualityPolicy::kH264ProfileMain));
  assert(!WmfScreenQualityPolicy::ShouldEnableH264Cabac(
      WmfScreenQualityPolicy::kH264ProfileBase));

  assert(std::string(WmfScreenQualityPolicy::H264ProfileName(
             WmfScreenQualityPolicy::kH264ProfileHigh)) == "High");
  assert(std::string(WmfScreenQualityPolicy::H264ProfileName(
             WmfScreenQualityPolicy::kH264ProfileMain)) == "Main");
  assert(std::string(WmfScreenQualityPolicy::H264ProfileName(
             WmfScreenQualityPolicy::kH264ProfileBase)) == "Base");
}

void TestPeriodicScreenIdrPolicy() {
  // Large screen GOP ceiling (3600 frames) avoids forcing IDRs every 10-15s
  // while still bounding explicit caller overrides and non-screen streams.
  assert(WmfScreenQualityPolicy::EffectiveGopSize(0, true) == 3600);
  assert(WmfScreenQualityPolicy::EffectiveGopSize(3000, true) == 3000);
  assert(WmfScreenQualityPolicy::EffectiveGopSize(5000, true) == 3600);
  assert(WmfScreenQualityPolicy::EffectiveGopSize(120, true) == 120);
  assert(WmfScreenQualityPolicy::EffectiveGopSize(5000, false) == 5000);

  // First frame always forces IDR.
  assert(WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 0, 0, 1000, -1, 10'000'000, 3600));

  // Idle screen (< 60 delta frames) does not spam periodic IDRs even after 120s.
  assert(!WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 50, 49, 130'000, 10'000, 15'000'000, 3600));

  // Must NOT trigger at 600 frames / 15s (which previously caused a self-
  // inflicted congestion loop at 1.2 Mbps on 1440p H.264 streams).
  assert(!WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 600, 600, 25'000, 10'000, 1'200'000, 3600));
  assert(!WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 600, 600, 25'000, 10'000, 15'000'000, 3600));

  // Active P2P screen (>= 4 Mbps, >= 60 frames) refreshes after 45s.
  assert(!WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 1000, 900, 54'999, 10'000, 15'000'000, 3600));
  assert(WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 1000, 900, 55'000, 10'000, 15'000'000, 3600));

  // Low-bitrate WAN/relay (< 4 Mbps) uses 90s cadence instead of 45s.
  assert(!WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 1000, 900, 99'999, 10'000, 1'200'000, 3600));
  assert(WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 1000, 900, 100'000, 10'000, 1'200'000, 3600));

  // Reaching effective GOP ceiling always triggers IDR.
  assert(WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 3600, 3600, 70'000, 10'000, 15'000'000, 3600));
}

void TestMaxQpPolicy() {
  // NVIDIA H.264 MFT screen content caps max QP at 43 to prevent QP-50
  // magenta/cyan chroma blotches while preserving TURN CBR headroom.
  assert(WmfScreenQualityPolicy::SelectMaxQp(
             /*allow_tuning=*/true, /*screen_content=*/true,
             /*quick_sync_desktop=*/false, /*is_nvidia_mft=*/true,
             /*is_h264=*/true, /*is_h265=*/false) == 43);
  // HEVC, non-NVIDIA, Quick Sync, non-screen, AV1, or retry-without-tuning
  // leave driver default untouched (0).
  assert(WmfScreenQualityPolicy::SelectMaxQp(
             true, true, false, true, false, true) == 0);
  assert(WmfScreenQualityPolicy::SelectMaxQp(
             true, true, false, false, true, false) == 0);
  assert(WmfScreenQualityPolicy::SelectMaxQp(
             true, true, true, true, true, false) == 0);
  assert(WmfScreenQualityPolicy::SelectMaxQp(
             true, false, false, true, true, false) == 0);
  assert(WmfScreenQualityPolicy::SelectMaxQp(
             true, true, false, true, false, false) == 0);
  assert(WmfScreenQualityPolicy::SelectMaxQp(
             false, true, false, true, true, false) == 0);
}

}  // namespace

int main() {
  TestBufferControlPolicy();
  TestQualityVsSpeedPolicy();
  TestH264ProfilePolicy();
  TestPeriodicScreenIdrPolicy();
  TestMaxQpPolicy();
  std::cout << "wmf_encoder_policy_test: ALL PASSED\n";
  return 0;
}
