#ifndef MINIRTC_TRANSPORT_TIMELINE_TRACE_H_
#define MINIRTC_TRANSPORT_TIMELINE_TRACE_H_

#include <atomic>
#include <cstdint>
#include <string_view>

#include "minirtc.h"

namespace minirtc::timeline_trace {

extern std::atomic<MiniRtcTimelineCallback> g_callback;

void SetCallback(MiniRtcTimelineCallback callback, void* user_data);

void EmitImpl(MiniRtcTimelineStage stage, int32_t status, uint32_t ssrc,
              uint32_t rtp_timestamp, uint32_t seq_nr, uint32_t bytes,
              int32_t aux0, int32_t aux1, uint32_t flags,
              std::string_view channel);

inline bool Enabled() {
  return g_callback.load(std::memory_order_acquire) != nullptr;
}

inline void Emit(MiniRtcTimelineStage stage, int32_t status, uint32_t ssrc,
                 uint32_t rtp_timestamp, uint32_t seq_nr, uint32_t bytes,
                 int32_t aux0, int32_t aux1, uint32_t flags,
                 std::string_view channel) {
  if (!g_callback.load(std::memory_order_acquire)) {
    return;
  }
  EmitImpl(stage, status, ssrc, rtp_timestamp, seq_nr, bytes, aux0, aux1, flags,
           channel);
}

}  // namespace minirtc::timeline_trace

#endif  // MINIRTC_TRANSPORT_TIMELINE_TRACE_H_
