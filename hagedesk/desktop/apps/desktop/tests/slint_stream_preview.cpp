// Renders the remote-session window in fixed states and writes each frame as
// a PPM image, so layout changes can be inspected without a live session.
//
// Usage: slint_stream_preview OUTPUT_DIRECTORY
#include "crossdesk_ui.h"
#include "slint_render_test_platform.h"
#include "fa_solid_900.h"

#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

void WritePpm(const RenderTestWindow& screen, const std::string& path) {
  std::ofstream out(path, std::ios::binary);
  out << "P6\n" << screen.extent.width << ' ' << screen.extent.height << "\n255\n";
  for (const auto& p : screen.pixels) {
    out.put(static_cast<char>(p.r));
    out.put(static_cast<char>(p.g));
    out.put(static_cast<char>(p.b));
  }
  std::cout << path << '\n';
}

slint::Image DesktopBackdrop(int width, int height) {
  slint::SharedPixelBuffer<slint::Rgb8Pixel> pixels(width, height);
  auto* data = pixels.begin();
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      auto& p = data[y * width + x];
      p.r = static_cast<uint8_t>(40 + 30 * y / height);
      p.g = static_cast<uint8_t>(90 + 50 * x / width);
      p.b = static_cast<uint8_t>(150 + 40 * y / height);
    }
  }
  return slint::Image(std::move(pixels));
}

void RenderStates(RenderTestPlatform& platform, const std::string& directory,
                  const std::string& tag, bool windows_titlebar) {
  auto stream = crossdesk::ui::StreamWindow::create();
  auto& screen = *platform.adapter;
  stream->window().set_size(slint::LogicalSize({1280, 720}));
  if (stream->window().window_handle().register_font_from_data(
          fa_solid_900_ttf, fa_solid_900_ttf_len)) {
    std::cerr << "Font Awesome registration failed\n";
  }
  stream->set_windows_titlebar(windows_titlebar);
  if (windows_titlebar) {
    stream->global<crossdesk::ui::WindowsTitlebarTheme>().set_custom_caption_buttons(true);
  }
  stream->set_device_name("YJH-公司台式机");
  stream->set_session_running(true);
  stream->set_display_windows_supported(true);
  stream->set_displays(std::make_shared<slint::VectorModel<slint::SharedString>>(
      std::vector<slint::SharedString>{"显示器 1", "显示器 2", "显示器 3"}));
  // Tab captions: the monitor model when the controlled computer reports one,
  // otherwise its resolution.
  stream->set_display_details(std::make_shared<slint::VectorModel<slint::SharedString>>(
      std::vector<slint::SharedString>{"(P6)", "(S27H85x)", "1920×1080"}));
  stream->set_display_full_names(std::make_shared<slint::VectorModel<slint::SharedString>>(
      std::vector<slint::SharedString>{"显示器 1 (P6)", "显示器 2 (S27H85x)",
                                       "显示器 3 (DISPLAY3)"}));
  stream->set_has_frame(true);
  stream->set_frame(DesktopBackdrop(1280, 690));
  stream->on_switch_display([&](int index) { stream->set_selected_display(index); });
  stream->show();
  screen.Settle();

  const std::string prefix = directory + "/stream-" + tag;
  WritePpm(screen, prefix + "-1-collapsed.ppm");

  const int top = int(stream->get_video_area_top());
  // The logo reveals the control bar; display buttons follow it at 32 px steps.
  screen.Click(19, top + 19);
  WritePpm(screen, prefix + "-2-expanded.ppm");

  stream->window().dispatch_pointer_move_event(
      slint::LogicalPosition({91, float(top + 19)}));
  screen.Settle(45);  // Tooltip delay is 450 ms.
  WritePpm(screen, prefix + "-3-hover-second-display.ppm");

  stream->window().dispatch_pointer_move_event(
      slint::LogicalPosition({700, float(top + 300)}));
  screen.Click(91, top + 19);
  WritePpm(screen, prefix + "-4-second-display.ppm");

  // Render UU-style Security Status popup and Network Latency popup previews.
  stream->set_device_name("G1");
  stream->set_displays(std::make_shared<slint::VectorModel<slint::SharedString>>(
      std::vector<slint::SharedString>{"显示屏 1"}));
  stream->set_display_details(std::make_shared<slint::VectorModel<slint::SharedString>>(
      std::vector<slint::SharedString>{"(UGREEN)"}));
  stream->set_display_full_names(std::make_shared<slint::VectorModel<slint::SharedString>>(
      std::vector<slint::SharedString>{"显示屏 1 (UGREEN)"}));
  stream->set_selected_display(0);
  stream->set_privacy_can_toggle(true);
  stream->set_privacy_active(false);
  stream->set_audio_enabled(true);
  stream->set_lock_on_disconnect(false);
  stream->set_stats_rtt_ms(4);
  stream->set_stats_connection_latency("4 ms");
  stream->set_stats_video_latency("8 ms");
  stream->set_stats_fps("25");
  stream->set_stats_bandwidth_text("372.3 Kbps");
  stream->set_stats_loss_text("0.0%");
  stream->set_stats_channel_text("UDP P2P");
  stream->set_stats_remote_ip("39.71.83.11");
  stream->set_stats_local_ip("39.78.121.32");
  stream->set_stats_client_version("v1.1.2");
  stream->set_stats_resolution("2560×1440");
  stream->set_stats_codec_hw("硬编/硬解");
  stream->set_stats_codec_mode("H265");
  stream->set_stats_encoder("H265 (D3D11VA)");
  // Collapse control bar first
  screen.Click(19, top + 19);
  stream->set_title_security_open(true);
  stream->set_title_stats_open(false);
  screen.Settle();
  WritePpm(screen, prefix + "-5-security-popup.ppm");

  stream->set_title_security_open(false);
  stream->set_title_stats_open(true);
  screen.Settle();
  WritePpm(screen, prefix + "-6-network-popup.ppm");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "Usage: slint_stream_preview OUTPUT_DIRECTORY\n";
    return 2;
  }
  auto platform = std::make_unique<RenderTestPlatform>();
  auto* backend = platform.get();
  slint::platform::set_platform(std::move(platform));
  RenderStates(*backend, argv[1], "caption", true);
  RenderStates(*backend, argv[1], "strip", false);
  return 0;
}
