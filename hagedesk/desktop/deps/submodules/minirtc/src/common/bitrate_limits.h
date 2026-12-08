#ifndef MINIRTC_BITRATE_LIMITS_H_
#define MINIRTC_BITRATE_LIMITS_H_

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string_view>

namespace minirtc {

inline constexpr int kDefaultMaxNetworkBitrateBps = 20'000'000;
inline constexpr int kDefaultMaxEncoderBitrateBps = 30'000'000;
inline constexpr int kMaxEncoderOvershootPercent = 50;

struct StartingBitrates {
  int direct_bps = 2'500'000;
  int relay_bps = 1'500'000;
  // Sender ceiling while the selected ICE path is relayed. Zero keeps the
  // upstream probing behaviour. A relay with a hard egress policer drops
  // heavily once a startup probe outruns its sustained rate, so an operator
  // can bound the video budget and probe targets instead.
  int relay_max_bps = 0;

  static bool IsValid(int bps) {
    return bps >= 300'000 && bps <= kDefaultMaxNetworkBitrateBps;
  }

  static bool IsValidRelayMax(int bps) { return bps == 0 || IsValid(bps); }

  static StartingBitrates Normalize(int direct_bps, int relay_bps,
                                    int relay_max_bps = 0) {
    StartingBitrates rates;
    if (IsValid(direct_bps)) rates.direct_bps = direct_bps;
    if (IsValid(relay_bps)) rates.relay_bps = relay_bps;
    if (IsValidRelayMax(relay_max_bps)) rates.relay_max_bps = relay_max_bps;
    // Never begin a relay session above its own ceiling.
    if (rates.relay_max_bps > 0 && rates.relay_bps > rates.relay_max_bps)
      rates.relay_bps = rates.relay_max_bps;
    return rates;
  }

  static int Parse(std::string_view value, int fallback) {
    if (value.empty()) return fallback;
    int bps = 0;
    const auto result =
        std::from_chars(value.data(), value.data() + value.size(), bps);
    return result.ec == std::errc{} &&
                   result.ptr == value.data() + value.size() && IsValid(bps)
               ? bps : fallback;
  }

  // "0" disables the relay ceiling; an absent or malformed value uses fallback.
  static int ParseRelayMax(std::string_view value, int fallback = 0) {
    if (value.empty()) return fallback;
    int bps = 0;
    const auto result =
        std::from_chars(value.data(), value.data() + value.size(), bps);
    return result.ec == std::errc{} &&
                   result.ptr == value.data() + value.size() &&
                   IsValidRelayMax(bps)
               ? bps : fallback;
  }
};

inline int ClampEncoderTargetBitrate(int bitrate, int max_bitrate) {
  return std::min(bitrate, max_bitrate);
}

inline int EncoderPeakBitrate(int target_bitrate, int max_bitrate) {
  const int64_t peak_bitrate =
      static_cast<int64_t>(target_bitrate) *
      (100 + kMaxEncoderOvershootPercent) / 100;
  return static_cast<int>(
      std::min<int64_t>(peak_bitrate, static_cast<int64_t>(max_bitrate)));
}

inline int EncoderOvershootPercent(int target_bitrate, int max_bitrate) {
  if (target_bitrate <= 0 || target_bitrate >= max_bitrate) {
    return 0;
  }
  const int64_t allowed_percent =
      static_cast<int64_t>(max_bitrate - target_bitrate) * 100 /
      target_bitrate;
  return static_cast<int>(std::min<int64_t>(
      allowed_percent, static_cast<int64_t>(kMaxEncoderOvershootPercent)));
}

}  // namespace minirtc

#endif  // MINIRTC_BITRATE_LIMITS_H_
