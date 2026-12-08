#include <iostream>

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

void TestPeriodicScreenIdrPolicy() {
  assert(WmfScreenQualityPolicy::EffectiveGopSize(3000, true) == 600);
  assert(WmfScreenQualityPolicy::EffectiveGopSize(120, true) == 120);
  assert(WmfScreenQualityPolicy::EffectiveGopSize(3000, false) == 3000);

  // First frame always forces IDR.
  assert(WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 0, 0, 1000, -1, 10'000'000, 600));

  // Idle screen (< 60 delta frames) does not spam periodic IDRs even after 120s.
  assert(!WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 50, 49, 130'000, 10'000, 15'000'000, 600));

  // Active P2P screen (>= 4 Mbps, >= 60 frames) refreshes after 30s.
  assert(!WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 100, 90, 39'999, 10'000, 15'000'000, 600));
  assert(WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 100, 90, 40'000, 10'000, 15'000'000, 600));

  // Low-bitrate relay (< 4 Mbps) uses 60s cadence instead of 30s.
  assert(!WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 100, 90, 50'000, 10'000, 1'500'000, 600));
  assert(WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 100, 90, 70'000, 10'000, 1'500'000, 600));

  // Reaching effective GOP count always triggers IDR.
  assert(WmfScreenQualityPolicy::ShouldForcePeriodicScreenIdr(
      true, 600, 600, 20'000, 10'000, 15'000'000, 600));
}

}  // namespace

int main() {
  TestBufferControlPolicy();
  TestQualityVsSpeedPolicy();
  TestPeriodicScreenIdrPolicy();
  std::cout << "wmf_encoder_policy_test: ALL PASSED\n";
  return 0;
}
