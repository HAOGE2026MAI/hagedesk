#include <iostream>

#include "bitrate_limits.h"
#include "probe_controller.h"
#include "video_adaptation_policy.h"

#undef NDEBUG
#include <cassert>

namespace {

using minirtc::StartingBitrates;
using minirtc::webrtc::BandwidthLimitedCause;
using minirtc::webrtc::DataRate;
using minirtc::webrtc::NetworkAvailability;
using minirtc::webrtc::ProbeController;
using minirtc::webrtc::TimeDelta;
using minirtc::webrtc::Timestamp;

void InitController(ProbeController& controller, bool relay,
                    DataRate start_rate, DataRate max_rate, Timestamp t0) {
  controller.SetRelayPath(relay);
  controller.EnablePeriodicAlrProbing(true);
  controller.OnVideoPacketSent();
  NetworkAvailability net;
  net.at_time = t0;
  net.network_available = true;
  (void)controller.OnNetworkAvailability(net);
  auto startup = controller.SetBitrates(DataRate::BitsPerSec(300'000),
                                        start_rate, max_rate, t0);
  assert(!startup.empty());
  controller.OnTransportFeedback(t0, TimeDelta::Millis(5));
  controller.SetTransportLossSample(100, 0);
}

// Reproduces the exact dual-endpoint log scenario: direct P2P drops to 1.2 Mbps
// after transient overuse while active 1440p video keeps in_alr == false.
// Without non-ALR direct recovery, ProbeController never probes again.
void TestDirectNonAlrRecoveryBreaksDeadlock() {
  ProbeController pc(/*require_video=*/true);
  const DataRate kMax = DataRate::BitsPerSec(20'000'000);
  InitController(pc, /*relay=*/false, DataRate::BitsPerSec(6'000'000), kMax,
                 Timestamp::Millis(1'000));

  // Finish startup probing window so state enters kProbingComplete.
  pc.OnTransportFeedback(Timestamp::Millis(2'500), TimeDelta::Millis(4));
  auto idle = pc.Process(Timestamp::Millis(2'500));
  assert(idle.empty());

  // Transient overuse collapses BWE to 1.2 Mbps while NOT in ALR.
  pc.SetAlrStartTime(std::nullopt);
  pc.OnTransportFeedback(Timestamp::Millis(3'000), TimeDelta::Millis(6));
  (void)pc.SetEstimatedBitrate(
      DataRate::BitsPerSec(1'200'000),
      BandwidthLimitedCause::kDelayBasedLimitedDelayIncreased,
      Timestamp::Millis(3'000));

  // Overuse clears 500 ms later with 0% loss; still NOT in ALR.
  pc.OnTransportFeedback(Timestamp::Millis(3'500), TimeDelta::Millis(4));
  pc.SetTransportLossSample(120, 0);
  (void)pc.SetEstimatedBitrate(DataRate::BitsPerSec(1'200'000),
                               BandwidthLimitedCause::kDelayBasedLimited,
                               Timestamp::Millis(3'500));

  // Must wait for the 5 s direct recovery cooldown after congestion.
  pc.OnTransportFeedback(Timestamp::Millis(7'900), TimeDelta::Millis(4));
  assert(pc.Process(Timestamp::Millis(7'900)).empty());

  // At t = 8.0 s (5 s after last congestion at 3.0 s), direct recovery probes!
  pc.OnTransportFeedback(Timestamp::Millis(8'000), TimeDelta::Millis(4));
  auto probes = pc.Process(Timestamp::Millis(8'000));
  assert(probes.size() == 1);
  // 1.2 Mbps * 1.8 = 2.16 Mbps
  assert(probes[0].target_data_rate == DataRate::BitsPerSec(2'160'000));

  // When the probe succeeds, ContinueProbing exponentially chains upward.
  pc.OnProbeResult(probes[0].id, 1.0);
  pc.OnTransportFeedback(Timestamp::Millis(8'100), TimeDelta::Millis(4));
  auto chain = pc.SetEstimatedBitrate(DataRate::BitsPerSec(2'160'000),
                                      BandwidthLimitedCause::kDelayBasedLimited,
                                      Timestamp::Millis(8'100));
  assert(chain.size() == 1);
  assert(chain[0].target_data_rate > DataRate::BitsPerSec(4'000'000));
}

// On a genuinely capped WAN link where recovery probes yield no gain or induce
// overuse, backoff must expand exponentially (5s -> 10s -> 20s -> ...) instead
// of hammering the link every 5 seconds.
void TestDirectRecoveryBacksOffAtRealCeiling() {
  ProbeController pc(/*require_video=*/true);
  const DataRate kMax = DataRate::BitsPerSec(20'000'000);
  InitController(pc, /*relay=*/false, DataRate::BitsPerSec(3'000'000), kMax,
                 Timestamp::Millis(1'000));

  // Complete startup probing.
  pc.OnTransportFeedback(Timestamp::Millis(2'500), TimeDelta::Millis(10));
  (void)pc.Process(Timestamp::Millis(2'500));
  pc.SetAlrStartTime(std::nullopt);

  // First recovery probe fires at t = 6.0 s (5 s after startup probe at 1.0 s).
  pc.OnTransportFeedback(Timestamp::Millis(6'000), TimeDelta::Millis(10));
  auto p1 = pc.Process(Timestamp::Millis(6'000));
  assert(p1.size() == 1);

  // Probe triggers overuse 200 ms later -> backoff doubles to 10 s.
  pc.OnTransportFeedback(Timestamp::Millis(6'200), TimeDelta::Millis(25));
  (void)pc.SetEstimatedBitrate(
      DataRate::BitsPerSec(2'600'000),
      BandwidthLimitedCause::kDelayBasedLimitedDelayIncreased,
      Timestamp::Millis(6'200));
  // Complete waiting state via timeout.
  pc.OnTransportFeedback(Timestamp::Millis(7'500), TimeDelta::Millis(10));
  (void)pc.SetEstimatedBitrate(DataRate::BitsPerSec(2'600'000),
                               BandwidthLimitedCause::kDelayBasedLimited,
                               Timestamp::Millis(7'500));
  assert(pc.Process(Timestamp::Millis(7'500)).empty());

  // Must NOT probe after only 5 s (at t = 12.0 s); backoff is now 10 s (until 16.2 s).
  pc.OnTransportFeedback(Timestamp::Millis(12'000), TimeDelta::Millis(10));
  assert(pc.Process(Timestamp::Millis(12'000)).empty());
  pc.OnTransportFeedback(Timestamp::Millis(16'100), TimeDelta::Millis(10));
  assert(pc.Process(Timestamp::Millis(16'100)).empty());

  // At t = 16.2 s (10 s after congestion at 6.2 s), second recovery probe fires.
  pc.OnTransportFeedback(Timestamp::Millis(16'200), TimeDelta::Millis(10));
  auto p2 = pc.Process(Timestamp::Millis(16'200));
  assert(p2.size() == 1);

  // If this probe times out with zero gain (< 15%), backoff doubles again to 20 s.
  pc.OnTransportFeedback(Timestamp::Millis(17'500), TimeDelta::Millis(10));
  assert(pc.Process(Timestamp::Millis(17'500)).empty());
  pc.OnTransportFeedback(Timestamp::Millis(30'000), TimeDelta::Millis(10));
  assert(pc.Process(Timestamp::Millis(30'000)).empty());
  pc.OnTransportFeedback(Timestamp::Millis(37'500), TimeDelta::Millis(10));
  auto p3 = pc.Process(Timestamp::Millis(37'500));
  assert(p3.size() == 1);
}

// Settled loss or stale feedback must strictly block direct recovery probes.
void TestDirectRecoveryRespectsLossAndFeedbackFreshness() {
  ProbeController pc(/*require_video=*/true);
  InitController(pc, /*relay=*/false, DataRate::BitsPerSec(1'500'000),
                 DataRate::BitsPerSec(20'000'000), Timestamp::Millis(1'000));
  pc.OnTransportFeedback(Timestamp::Millis(2'500), TimeDelta::Millis(5));
  (void)pc.Process(Timestamp::Millis(2'500));
  pc.SetAlrStartTime(std::nullopt);

  // Non-zero settled loss suppresses direct recovery.
  pc.OnTransportFeedback(Timestamp::Millis(7'000), TimeDelta::Millis(5));
  pc.SetTransportLossSample(100, 1);
  assert(pc.Process(Timestamp::Millis(7'000)).empty());

  // Stale feedback (> 1s) suppresses direct recovery even with 0 loss.
  pc.SetTransportLossSample(100, 0);
  assert(pc.Process(Timestamp::Millis(13'000)).empty());

  // Fresh feedback after the 5 s loss cooldown allows probing again.
  pc.OnTransportFeedback(Timestamp::Millis(13'000), TimeDelta::Millis(5));
  auto probes = pc.Process(Timestamp::Millis(13'000));
  assert(probes.size() == 1);
}

// Relay paths must NEVER trigger non-ALR direct recovery probing.
void TestRelayPathNeverTriggersDirectRecovery() {
  ProbeController pc(/*require_video=*/true);
  InitController(pc, /*relay=*/true, DataRate::BitsPerSec(1'400'000),
                 DataRate::BitsPerSec(20'000'000), Timestamp::Millis(1'000));

  // Drain any bounded relay startup retries.
  for (int64_t t = 2'000; t <= 20'000; t += 1'000) {
    pc.OnTransportFeedback(Timestamp::Millis(t), TimeDelta::Millis(20));
    pc.SetTransportLossSample(100, 0);
    (void)pc.Process(Timestamp::Millis(t));
  }

  // Now outside ALR at 1.4 Mbps on relay: Process must remain silent.
  pc.SetAlrStartTime(std::nullopt);
  for (int64_t t = 25'000; t <= 60'000; t += 5'000) {
    pc.OnTransportFeedback(Timestamp::Millis(t), TimeDelta::Millis(20));
    pc.SetTransportLossSample(100, 0);
    auto probes = pc.Process(Timestamp::Millis(t));
    assert(probes.empty());
  }
}

void TestStartingBitrateDefaults() {
  StartingBitrates defaults;
  assert(defaults.direct_bps == 6'000'000);
  assert(defaults.relay_bps == 1'500'000);
  assert(defaults.relay_max_bps == 0);

  // Relay max ceiling still clamps relay_bps cleanly.
  auto capped = StartingBitrates::Normalize(6'000'000, 1'500'000, 1'200'000);
  assert(capped.direct_bps == 6'000'000);
  assert(capped.relay_bps == 1'200'000);
  assert(capped.relay_max_bps == 1'200'000);
}

void TestStaticQualityRefinementPolicy() {
  using minirtc::VideoAdaptationPolicy;

  // Baseline valid P2P screen-content refinement trigger after static hold.
  assert(VideoAdaptationPolicy::ShouldTriggerStaticQualityRefine(
      /*is_screen_content=*/true, /*is_relay_path=*/false,
      /*needs_refine=*/true, /*static_content_candidate=*/true,
      /*static_duration_ms=*/VideoAdaptationPolicy::kStaticRefineHoldMs,
      /*now_ms=*/5'000, /*last_refine_ms=*/0,
      /*target_bitrate_bps=*/8'000'000, /*pacer_queue_ms=*/5));

  // Relay path must never fire static-settle IDR bursts.
  assert(!VideoAdaptationPolicy::ShouldTriggerStaticQualityRefine(
      true, /*is_relay_path=*/true, true, true, 1'000, 5'000, 0, 8'000'000, 0));

  // Must wait for full static hold window (450 ms).
  assert(!VideoAdaptationPolicy::ShouldTriggerStaticQualityRefine(
      true, false, true, true,
      VideoAdaptationPolicy::kStaticRefineHoldMs - 1, 5'000, 0, 8'000'000, 0));

  // Must respect cooldown (3000 ms) since last refinement IDR.
  assert(!VideoAdaptationPolicy::ShouldTriggerStaticQualityRefine(
      true, false, true, true, 1'000, 7'999, 5'000, 8'000'000, 0));
  assert(VideoAdaptationPolicy::ShouldTriggerStaticQualityRefine(
      true, false, true, true, 1'000, 8'000, 5'000, 8'000'000, 0));

  // Low bandwidth (< 3 Mbps) or congested pacer (> 20 ms) suppresses IDR.
  assert(!VideoAdaptationPolicy::ShouldTriggerStaticQualityRefine(
      true, false, true, true, 1'000, 10'000, 0,
      VideoAdaptationPolicy::kStaticRefineMinBitrateBps - 1, 0));
  assert(!VideoAdaptationPolicy::ShouldTriggerStaticQualityRefine(
      true, false, true, true, 1'000, 10'000, 0, 8'000'000,
      VideoAdaptationPolicy::kStaticRefineMaxPacerQueueMs + 1));

  // Non-screen, already-clean, or non-static frames do not trigger.
  assert(!VideoAdaptationPolicy::ShouldTriggerStaticQualityRefine(
      false, false, true, true, 1'000, 10'000, 0, 8'000'000, 0));
  assert(!VideoAdaptationPolicy::ShouldTriggerStaticQualityRefine(
      true, false, false, true, 1'000, 10'000, 0, 8'000'000, 0));
  assert(!VideoAdaptationPolicy::ShouldTriggerStaticQualityRefine(
      true, false, true, false, 1'000, 10'000, 0, 8'000'000, 0));
}

}  // namespace

int main() {
  TestDirectNonAlrRecoveryBreaksDeadlock();
  TestDirectRecoveryBacksOffAtRealCeiling();
  TestDirectRecoveryRespectsLossAndFeedbackFreshness();
  TestRelayPathNeverTriggersDirectRecovery();
  TestStartingBitrateDefaults();
  TestStaticQualityRefinementPolicy();
  std::cout << "direct_bwe_recovery_test: ALL PASSED\n";
  return 0;
}
