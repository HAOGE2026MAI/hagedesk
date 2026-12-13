#include "crossdesk_ui.h"
#include "rendering/video_presentation_size.h"

#include <slint-platform.h>

#include <cmath>
#include <iostream>
#include <memory>

namespace {

class TestWindow : public slint::platform::WindowAdapter {
 public:
  slint::platform::SoftwareRenderer software{
      slint::platform::SoftwareRenderer::RepaintBufferType::ReusedBuffer};
  float scale_factor = 1.0f;
  slint::PhysicalSize current = slint::PhysicalSize({1280, 720});

  slint::PhysicalSize size() override { return current; }
  slint::platform::AbstractRenderer& renderer() override { return software; }
  void request_redraw() override {}

  void set_size(slint::PhysicalSize size) override {
    current = size;
    window().dispatch_resize_event(slint::LogicalSize(
        {static_cast<float>(size.width) / scale_factor,
         static_cast<float>(size.height) / scale_factor}));
  }
};

class TestPlatform : public slint::platform::Platform {
 public:
  TestWindow* adapter = nullptr;
  std::unique_ptr<slint::platform::WindowAdapter> create_window_adapter() override {
    auto result = std::make_unique<TestWindow>();
    adapter = result.get();
    return result;
  }
};

int failures = 0;

void Check(bool condition, const char* what) {
  if (condition) return;
  std::cerr << "FAILED: " << what << '\n';
  ++failures;
}

}  // namespace

int main() {
  auto platform = std::make_unique<TestPlatform>();
  auto* backend = platform.get();
  slint::platform::set_platform(std::move(platform));
  auto stream = crossdesk::ui::StreamWindow::create();
  stream->window().dispatch_resize_event(slint::LogicalSize({1280, 720}));
  stream->show();

  Check(stream->get_minimum_client_width() == 640.0f,
        "minimum client width is 640");
  Check(stream->get_minimum_client_height() == 400.0f,
        "minimum client height includes the windowed titlebar");

  // The sizing inset must stay windowed even while the window is fullscreen;
  // otherwise returning from fullscreen sizes the client area 40px short.
  Check(stream->get_windowed_video_area_top() == 40.0f,
        "windowed inset excludes fullscreen state");
  stream->set_fullscreen_enabled(true);
  Check(stream->get_windowed_video_area_top() == 40.0f,
        "windowed inset is independent of fullscreen");
  stream->set_fullscreen_enabled(false);

  stream->set_native_size_feedback_code(3);
  Check(stream->get_native_size_feedback_code() == 3,
        "feedback code property round-trips");
  stream->set_native_size_feedback_code(0);

  bool native = false;
  stream->on_set_native_video_size([&](bool enabled) {
    native = enabled;
    if (enabled) {
      // The decision is tested separately; this verifies the Slint physical
      // client-size API used by the production path.
      stream->window().set_size(slint::PhysicalSize({2560, 1480}));
    } else {
      stream->window().set_size(slint::PhysicalSize({1280, 720}));
    }
  });
  stream->set_native_video_size_index(1);
  stream->invoke_set_native_video_size(true);
  Check(native, "native-size callback receives true");
  Check(stream->get_native_video_size_index() == 1,
        "native-size index selects original pixels");
  Check(stream->window().size() == slint::PhysicalSize({2560, 1480}),
        "physical client size is applied without logical rounding");

  stream->set_has_frame(true);
  stream->set_native_crop_active(true);
  stream->set_native_crop_x(960);
  stream->set_native_crop_y(580);
  stream->set_native_crop_width(1920);
  stream->set_native_crop_height(1000);
  Check(stream->get_native_crop_active() &&
            stream->get_native_crop_x() == 960 &&
            stream->get_native_crop_y() == 580 &&
            stream->get_native_crop_width() == 1920 &&
            stream->get_native_crop_height() == 1000,
        "native crop source properties round-trip");
  const auto crop_frame = stream->get_video_frame();
  Check(crop_frame.width == 2560.0f && crop_frame.height == 1440.0f &&
            crop_frame.x == 0.0f && crop_frame.y == 0.0f,
        "native crop input surface covers the full video area");
  stream->set_native_crop_active(false);

  stream->invoke_set_native_video_size(false);
  Check(!native, "native-size callback receives false");
  Check(stream->window().size() == slint::PhysicalSize({1280, 720}),
        "fit-window size is restored");

  stream->set_native_video_size_index(0);
  Check(stream->get_native_video_size_index() == 0,
        "fit-window index is selectable");

  const auto decision = crossdesk::video_presentation::DecideNativeWindowSize(
      2560, 1440, stream->get_windowed_video_area_top(), 1.0f, 2560, 2000, 2560,
      1440, static_cast<int>(stream->get_minimum_client_width()),
      static_cast<int>(stream->get_minimum_client_height()));
  Check(decision.action ==
            crossdesk::video_presentation::NativeSizeAction::kWindowed,
        "source matching the display is windowed when usable space allows");
  Check(decision.client_width == 2560 && decision.client_height == 1480,
        "windowed client size includes the windowed titlebar");

  for (const float dpi_scale : {1.25f, 1.5f}) {
    backend->adapter->scale_factor = dpi_scale;
    stream->window().dispatch_scale_factor_change_event(dpi_scale);
    const int title_px =
        static_cast<int>(std::lround(stream->get_windowed_video_area_top() * dpi_scale));
    const auto d1280 = crossdesk::video_presentation::DecideNativeWindowSize(
        1280, 720, stream->get_windowed_video_area_top(), dpi_scale, 2560, 1400,
        2560, 1440, static_cast<int>(stream->get_minimum_client_width()),
        static_cast<int>(stream->get_minimum_client_height()));
    Check(d1280.action == crossdesk::video_presentation::NativeSizeAction::kWindowed &&
              d1280.client_width == 1280 &&
              d1280.client_height == 720 + title_px,
          "high-DPI windowed native size reserves scaled titlebar in physical pixels");
    stream->window().set_size(slint::PhysicalSize(
        {static_cast<uint32_t>(d1280.client_width),
         static_cast<uint32_t>(d1280.client_height)}));
    const auto vp = crossdesk::video_presentation::NativeViewportFor(
        1280, 720, d1280.client_width, d1280.client_height - title_px,
        title_px, 0, 0);
    Check(vp.y == title_px && vp.width == 1280 && vp.height == 720 &&
              vp.crop_width == 1280 && vp.crop_height == 720 && !vp.cropped,
          "high-DPI Slint StreamWindow maps 1:1 physical viewport");
  }

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  std::cout << "slint_native_size_test: ALL PASSED\n";
  return 0;
}
