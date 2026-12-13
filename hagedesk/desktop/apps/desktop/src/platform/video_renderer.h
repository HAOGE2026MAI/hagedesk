#ifndef CROSSDESK_GUI_PLATFORM_VIDEO_RENDERER_H_
#define CROSSDESK_GUI_PLATFORM_VIDEO_RENDERER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "minirtc.h"
#include "rendering/video_latency.h"

namespace crossdesk {

// Physical-pixel rectangle in the uploaded source texture. Used only for
// original-pixel panning; ordinary fit rendering passes no crop.
struct VideoCrop {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
};

// Platform-independent contract for the native stream video renderer.
//
// Frame submission and snapshot methods may be called from MiniRTC callback
// threads. Surface setup, rendering and teardown remain backend-specific and
// are driven by the Slint presentation module on the UI thread.
class VideoRenderer {
public:
  enum class SubmitResult {
    submitted,
    not_selected,
    dropped,
    failed,
  };

  enum class RenderResult {
    rendered,
    idle,
    empty,
    failed,
  };

  struct RenderOutcome {
    RenderResult result = RenderResult::failed;
    int width = 0;
    int height = 0;
    uint64_t sequence = 0;
  };

  struct RenderTraceSample {
    uint64_t wall_us = 0;
    uint64_t steady_us = 0;
    uint64_t sequence = 0;
    int width = 0;
    int height = 0;
    RenderResult result = RenderResult::idle;
    bool new_texture_upload = false;
    bool same_sequence_redraw = false;
    bool cuda_busy_defer = false;
    uint64_t cuda_fence_wait_us = 0;
    uint64_t cuda_map_us = 0;
    uint64_t cuda_memcpy_us = 0;
    uint64_t cuda_unmap_us = 0;
    uint64_t scale_pass_us = 0;
    uint64_t gl_draw_us = 0;
  };

  virtual ~VideoRenderer() = default;

  virtual bool IsReady() const = 0;

  // True only while the renderer can accept and present native frames. Metal
  // additionally requires attachment to an AppKit view; OpenGL requires an
  // active Slint rendering context.
  virtual bool IsActive() const = 0;

  virtual bool SetSelectedStream(std::string remote_id) = 0;
  virtual void DiscardStream(std::string_view remote_id) = 0;

  virtual SubmitResult SubmitNv12(std::string_view remote_id,
                                  const uint8_t* data, size_t size, int width,
                                  int height,
                                  VideoLatencyFrame timing = {}) = 0;
  virtual SubmitResult SubmitCachedNv12(std::string_view remote_id,
                                        const uint8_t* data, size_t size,
                                        int width, int height,
                                        VideoLatencyFrame timing = {}) = 0;
  // Retains a platform-native decoded frame when the backend supports its
  // storage and handle types. Unsupported backends keep the default fallback.
  virtual SubmitResult SubmitNativeFrame(std::string_view,
                                         const MiniRtcNativeVideoFrame&,
                                         VideoLatencyFrame = {}) {
    return SubmitResult::failed;
  }

  virtual bool CopyLatestNv12(std::string_view remote_id,
                              std::vector<unsigned char>* output, int* width,
                              int* height) const = 0;

  // Post-scale Contrast Adaptive Sharpening (0=off, 1=medium, 2=strong).
  virtual void SetSharpeningLevel(int level) { (void)level; }

  // Optional per-frame instrumentation hook (zero timing overhead when unset).
  virtual void SetRenderTraceCallback(
      std::function<void(const RenderTraceSample&)> cb) {
    (void)cb;
  }
};

// Exactly one factory implementation is linked for the target platform.
std::unique_ptr<VideoRenderer> CreateVideoRenderer();

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_PLATFORM_VIDEO_RENDERER_H_
