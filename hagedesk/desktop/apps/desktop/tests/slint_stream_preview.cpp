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
                  const std::string& tag, bool windows_titlebar,
                  bool dark_theme = false) {
  auto stream = crossdesk::ui::StreamWindow::create();
  auto& screen = *platform.adapter;
  if (stream->window().window_handle().register_font_from_data(
          fa_solid_900_ttf, fa_solid_900_ttf_len)) {
    std::cerr << "Font Awesome registration failed\n";
  }
  stream->window().set_size(slint::LogicalSize({1280, 720}));
  stream->global<crossdesk::ui::HageTheme>().set_dark(dark_theme);
  stream->set_windows_titlebar(windows_titlebar);
  if (windows_titlebar) {
    const auto& theme = stream->global<crossdesk::ui::WindowsTitlebarTheme>();
    theme.set_custom_caption_buttons(true);
    theme.set_dark_mode(dark_theme);
    if (dark_theme) {
      theme.set_active_background(slint::Color::from_rgb_uint8(26, 33, 48));
      theme.set_active_text(slint::Color::from_rgb_uint8(241, 245, 249));
      theme.set_inactive_background(slint::Color::from_rgb_uint8(19, 25, 38));
      theme.set_inactive_text(slint::Color::from_rgb_uint8(148, 163, 184));
      theme.set_highlight(slint::Color::from_rgb_uint8(59, 130, 246));
    } else {
      theme.set_active_background(slint::Color::from_rgb_uint8(215, 220, 224));
      theme.set_active_text(slint::Color::from_rgb_uint8(38, 38, 38));
      theme.set_inactive_background(slint::Color::from_rgb_uint8(227, 231, 235));
      theme.set_inactive_text(slint::Color::from_rgb_uint8(107, 114, 128));
      theme.set_highlight(slint::Color::from_rgb_uint8(37, 99, 235));
    }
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

  if (windows_titlebar) {
    const float tabs_w = stream->get_windows_tabs_width();
    const float right_w = stream->get_windows_right_action_width();
    const float drag_span = 1280.0f - 138.0f - right_w - tabs_w;
    std::cout << "STREAM[" << tag << "] tabs_plus_status_w=" << tabs_w
              << " right_action_w=" << right_w
              << " draggable_span=" << drag_span << '\n';
    if (tabs_w < 300.0f || right_w > 120.0f || drag_span < 180.0f) {
      std::cerr << "FAIL: StreamWindow caption drag/status geometry invalid!\n";
      std::exit(1);
    }
  }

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

  // Render Session Protection and Connection Telemetry popup previews.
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
  stream->set_stats_client_version("v1.1.9");
  stream->set_stats_resolution("2560×1440");
  stream->set_stats_codec_hw("硬编/硬解");
  stream->set_stats_codec_mode("H265");
  stream->set_stats_encoder("H265 (D3D11VA)");
  stream->set_game_mouse_available(true);
  stream->set_microphone_visible(true);
  // Capture single-display G1 with expanded floating toolbar (direct comparison with screenshot 1 & 2)
  screen.Settle();
  WritePpm(screen, prefix + "-4b-g1-expanded.ppm");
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

  // Render Video Settings popup with 4:4:4 Lossless Color & FidelityFX CAS sharpening.
  stream->set_title_stats_open(false);
  auto& ss = stream->global<crossdesk::ui::StreamStrings>();
  ss.set_video_quality("画质");
  ss.set_quality_low("低");
  ss.set_quality_medium("中");
  ss.set_quality_high("高");
  ss.set_frame_rate("帧率");
  ss.set_adaptation_policy("适应策略");
  ss.set_priority_frame_rate("流畅优先");
  ss.set_priority_quality("画质优先");
  ss.set_priority_balanced("均衡");
  ss.set_color_mode("色彩模式");
  ss.set_color_mode_420("标准 4:2:0");
  ss.set_color_mode_444("无损 4:4:4");
  ss.set_color_mode_444_hint("需要两端均支持 H.265 4:4:4 硬件编解码");
  ss.set_video_sharpening("画面锐化");
  ss.set_sharpening_off("关闭");
  ss.set_sharpening_medium("适中");
  ss.set_sharpening_strong("锐利");
  ss.set_mouse_sensitivity("鼠标灵敏度");
  ss.set_wheel_sensitivity("滚轮灵敏度");
  ss.set_fullscreen("全屏");
  ss.set_exit_fullscreen("退出全屏");
  stream->set_video_settings_enabled(true);
  stream->set_high_frame_rate_supported(true);
  stream->set_color_444_supported(true);
  stream->set_color_mode_index(0);
  stream->set_video_sharpening_index(1);
  stream->set_video_quality_index(2);
  stream->set_frame_rate_index(1);
  stream->set_adaptation_policy_index(1);
  stream->set_session_relay_enabled(false);
  stream->set_session_relay_available(true);
  stream->set_fullscreen_shortcut_label("Ctrl+Alt+F");
  screen.Click(19, top + 19);
  screen.Settle();
  stream->set_video_menu_open(true);
  screen.Settle();
  WritePpm(screen, prefix + "-7-video-settings.ppm");

  // Render UU-aligned Control Center dropdown + Quality submenu side-by-side (Figure 2 & 3 comparison)
  stream->set_video_menu_open(false);
  screen.Click(19, top + 19);  // collapse floating toolbar
  stream->set_control_center_open(true);
  stream->set_control_center_submenu("quality");
  screen.Settle();
  WritePpm(screen, prefix + "-8-control-center-quality.ppm");
  stream->set_control_center_open(false);

  // Render floating toolbar network stats panel (concise resolution + hover detail)
  ss.set_stats_in("输入");
  ss.set_stats_out("输出");
  ss.set_stats_loss_rate("丢包率");
  ss.set_display_fps_label("显示帧率");
  ss.set_stats_resolution("分辨率");
  ss.set_stats_video_latency("视频延时");
  ss.set_stats_connection_latency("连接延时");
  ss.set_stats_connection_mode("连接模式");
  ss.set_stats_encryption("加密传输");
  ss.set_stats_encryption_enabled("已开启");
  ss.set_stats_encoder("被控端编码器");
  ss.set_stats_decoder("控制端解码器");
  std::vector<crossdesk::ui::NetworkStatsRow> stats_rows{
      {"视频", "33 kbps", "4 kbps", "0%"},
      {"音频", "0 bps", "0 bps", "0%"},
      {"数据", "11 kbps", "3 kbps", "0%"},
      {"总计", "45 kbps", "7 kbps", "0%"},
  };
  stream->set_stats_rows(
      std::make_shared<slint::VectorModel<crossdesk::ui::NetworkStatsRow>>(
          std::move(stats_rows)));
  stream->set_stats_fps("23");
  stream->set_stats_video_latency("30 ms");
  stream->set_stats_connection_latency("17 ms");
  stream->set_stats_connection_mode("直连");
  stream->set_stats_encryption_enabled(true);
  stream->set_stats_resolution("2560x1440");
  stream->set_stats_resolution_detail(
      "2560x1440 -> 2418x1360 (94.44%) · 4:2:0 · 保分辨率");
  stream->set_stats_encoder("NVENC (H.265)");
  stream->set_stats_decoder("NVDEC (H.265)");
  screen.Click(19, top + 19);  // expand floating toolbar
  stream->set_stats_visible(true);
  screen.Settle();
  WritePpm(screen, prefix + "-9-stats-panel.ppm");
  stream->set_stats_visible(false);
}

void RenderMainWorkspace(RenderTestPlatform& platform,
                         const std::string& directory,
                         const std::string& tag,
                         bool dark_theme) {
  auto main = crossdesk::ui::MainWindow::create();
  auto& screen = *platform.adapter;
  if (main->window().window_handle().register_font_from_data(
          fa_solid_900_ttf, fa_solid_900_ttf_len)) {
    std::cerr << "Font Awesome registration failed\n";
  }
  main->window().set_size(slint::LogicalSize({1100, 720}));
  main->global<crossdesk::ui::HageTheme>().set_dark(dark_theme);
  main->set_current_version("1.2.1");
  main->set_hage_windows_titlebar(true);
  main->set_hage_account_username("18353161552");
  main->set_hage_account_role("管理员");
  main->set_hage_local_host_name("YJH-工作室主机");
  main->set_hage_server_label("desk.hage.pw");
  main->set_signal_connected(true);

  std::vector<crossdesk::ui::HageDeviceItem> devices;
  {
    crossdesk::ui::HageDeviceItem d{};
    d.device_id = "448654326";
    d.alias = "DESKTOP-59VJCDF";
    d.os_type = "Windows";
    d.gpu_name = "NVIDIA GeForce GTX 1060 6GB";
    d.online = true;
    d.is_favorite = false;
    d.has_thumbnail = false;  // No wallpaper -> displays default Image 2!
    devices.push_back(d);
  }
  {
    crossdesk::ui::HageDeviceItem d{};
    d.device_id = "884920142";
    d.alias = "DESKTOP-2B8B8FA";
    d.os_type = "Windows";
    d.gpu_name = "NVIDIA GeForce RTX 4080";
    d.online = true;
    d.is_favorite = true;
    d.has_thumbnail = true;   // Simulated synced desktop wallpaper!
    d.thumbnail = DesktopBackdrop(960, 540);
    devices.push_back(d);
  }
  {
    crossdesk::ui::HageDeviceItem d{};
    d.device_id = "663109244";
    d.alias = "G1-主力渲染站";
    d.os_type = "Windows";
    d.gpu_name = "NVIDIA GeForce RTX 4090";
    d.online = true;
    d.is_favorite = true;
    d.has_thumbnail = true;
    d.thumbnail = DesktopBackdrop(960, 540);
    d.active_sessions = 1;
    d.connected = true;
    d.view_only = false;
    d.session_duration = "00:14:28";
    devices.push_back(d);
  }
  main->set_hage_devices(
      std::make_shared<slint::VectorModel<crossdesk::ui::HageDeviceItem>>(
          std::move(devices)));
  std::vector<crossdesk::ui::HageQuickAppItem> quick_apps{
      {"资源管理器", "explorer.exe"},
      {"性能监视", "taskmgr.exe"},
      {"终端", "wt.exe"},
      {"VS Code", "code"},
  };
  main->set_hage_quick_apps(
      std::make_shared<slint::VectorModel<crossdesk::ui::HageQuickAppItem>>(
          std::move(quick_apps)));
  main->show();
  screen.Settle();
  const float left_w = main->get_hage_caption_left_width();
  const float right_w = main->get_hage_caption_right_width();
  const bool blocked = main->get_hage_modal_blocking();
  std::cout << "MAIN[" << tag << "] caption_left=" << left_w
            << " caption_right=" << right_w
            << " draggable_span=" << (1100.0f - left_w - right_w)
            << " modal_blocking=" << blocked << '\n';
  if (blocked || left_w > 300.0f || right_w > 460.0f ||
      (1100.0f - left_w - right_w) < 400.0f) {
    std::cerr << "FAIL: MainWindow caption drag region invalid!\n";
    std::exit(1);
  }
  // Frame 1: Device 0 with luminous aurora default wallpaper + Liquid Glass "进入桌面 →" (idle)
  WritePpm(screen, directory + "/main-" + tag + "-default-wp.ppm");

  // Hover center of Hero Viewport to inspect Liquid Glass hover lift & glow
  main->window().dispatch_pointer_move_event(slint::LogicalPosition({680, 290}));
  screen.Settle();
  WritePpm(screen, directory + "/main-" + tag + "-default-wp-hover.ppm");

  // Click Device 1 (second 64px card in redesigned sidebar: y ~ 305)
  screen.Click(130, 305);
  screen.Settle();
  WritePpm(screen, directory + "/main-" + tag + "-custom-wp.ppm");

  // Click Device 2 (third 64px card in redesigned sidebar: y ~ 378) to inspect active remote session state
  screen.Click(130, 378);
  screen.Settle();
  WritePpm(screen, directory + "/main-" + tag + "-active.ppm");

  if (!dark_theme) {
    // Step 3 Subviews & Modals visual audit (Light theme)
    main->set_local_id("823 614 226");
    main->set_local_password("A7k9M2");
    main->set_hage_local_machine_id("HD-WIN-9F3C2E81A4B0");
    main->set_hage_device_bound(true);
    main->set_ip_direct_enabled(true);
    main->set_lan_listening(true);
    main->set_lan_listener_ip("192.168.1.105");
    // 1. Click "远程协助" in 3-col nav tray (middle tab: x ~ 137, y ~ 135)
    screen.Click(137, 135);
    screen.Settle();
    WritePpm(screen, directory + "/step3-assist.ppm");

    // 2. Click "IP直连" in bottom status bar (x ~ 38, y ~ 698)
    screen.Click(38, 698);
    screen.Settle();
    WritePpm(screen, directory + "/step3-ip-modal.ppm");

    // Dismiss IP modal by clicking outside (top-left backdrop), then open Account popover (x ~ 920, y ~ 23)
    screen.Click(30, 30);
    screen.Click(920, 23);
    screen.Settle();
    WritePpm(screen, directory + "/step3-account.ppm");

    // Dismiss Account popover, open Settings dialog with realistic Chinese labels
    screen.Click(30, 30);
    std::vector<slint::SharedString> gtexts(220, "");
    gtexts[34] = "保存";
    gtexts[54] = "设备墙";
    gtexts[113] = "常规设置";
    main->global<crossdesk::ui::GalleryStrings>().set_texts(
        std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(gtexts)));
    main->global<crossdesk::ui::UiStrings>().set_settings("系统设置");
    main->global<crossdesk::ui::UiStrings>().set_about("关于");
    main->global<crossdesk::ui::UiStrings>().set_check_for_updates("检查更新");
    main->global<crossdesk::ui::UiStrings>().set_version("版本");
    main->global<crossdesk::ui::UiStrings>().set_release_notes("更新日志");
    main->global<crossdesk::ui::UiStrings>().set_up_to_date("当前已是最新版本");
    main->global<crossdesk::ui::UiStrings>().set_copyright("Copyright (C) 2026 HageDesk Contributors");
    main->global<crossdesk::ui::UiStrings>().set_license("基于 GNU AGPL-3.0 开源协议发布");
    main->global<crossdesk::ui::UiStrings>().set_ok("确定");
    main->global<crossdesk::ui::UiStrings>().set_cancel("取消");
    main->set_current_version("1.2.4");
    main->set_hage_server_label("desk.hage.pw");
    main->set_settings_tab(0);
    main->set_settings_open(true);
    screen.Settle();
    WritePpm(screen, directory + "/step3-settings.ppm");
    main->set_settings_tab(2);
    screen.Settle();
    WritePpm(screen, directory + "/step3-settings-about.ppm");
    main->set_settings_open(false);
    main->set_update_check_status(crossdesk::ui::UpdateCheckStatus::UpToDate);
    main->set_about_page(crossdesk::ui::AboutPage::Overview);
    main->set_about_open(true);
    screen.Settle();
    WritePpm(screen, directory + "/step3-check-update.ppm");
    main->set_about_open(false);
  }
  if (dark_theme) {
    std::vector<slint::SharedString> gtexts(220, "");
    gtexts[34] = "保存";
    gtexts[54] = "设备墙";
    gtexts[113] = "常规设置";
    main->global<crossdesk::ui::GalleryStrings>().set_texts(
        std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(gtexts)));
    main->global<crossdesk::ui::UiStrings>().set_settings("系统设置");
    main->global<crossdesk::ui::UiStrings>().set_about("关于");
    main->global<crossdesk::ui::UiStrings>().set_release_notes("更新日志");
    main->global<crossdesk::ui::UiStrings>().set_copyright("Copyright (C) 2026 HageDesk Contributors");
    main->global<crossdesk::ui::UiStrings>().set_license("基于 GNU AGPL-3.0 开源协议发布");
    main->global<crossdesk::ui::UiStrings>().set_cancel("取消");
    main->set_current_version("1.2.4");
    main->set_hage_server_label("desk.hage.pw");
    main->set_settings_tab(0);
    main->set_settings_open(true);
    screen.Settle();
    WritePpm(screen, directory + "/step3-settings-dark.ppm");
    main->set_settings_tab(2);
    screen.Settle();
    WritePpm(screen, directory + "/step3-settings-about-dark.ppm");
    main->set_settings_open(false);
  }
}

void RenderGalleryWall(RenderTestPlatform& platform,
                       const std::string& directory) {
  auto wall = crossdesk::ui::MainWindow::create();
  auto& screen = *platform.adapter;
  if (wall->window().window_handle().register_font_from_data(
          fa_solid_900_ttf, fa_solid_900_ttf_len)) {
    std::cerr << "Font Awesome registration failed\n";
  }
  wall->window().set_size(slint::LogicalSize({1100, 720}));
  wall->global<crossdesk::ui::HageTheme>().set_dark(false);
  wall->set_gallery_mode(true);
  wall->set_gallery_count(6);
  wall->set_gallery_connected(4);
  wall->set_gallery_groups(std::make_shared<slint::VectorModel<slint::SharedString>>(
      std::vector<slint::SharedString>{"全部设备", "渲染农场", "办公区"}));
  std::vector<crossdesk::ui::GalleryTile> tiles;
  const char* names[6] = {"DESKTOP-2B8B8FA", "G1-主力渲染站", "DESKTOP-59VJCDF",
                          "工作室 Mac Mini", "测试机 Lab-04", "备用编译机"};
  for (int i = 0; i < 6; ++i) {
    crossdesk::ui::GalleryTile t{};
    t.id = slint::SharedString(std::to_string(823614220 + i));
    t.name = names[i];
    t.host_name = names[i];
    t.online = (i < 5);
    t.connected = (i < 4);
    t.presence_known = true;
    t.selected = (i == 0);
    t.has_frame = (i < 4);
    if (t.has_frame) t.frame = DesktopBackdrop(480, 270);
    t.status = t.online ? "在线待命" : "设备离线";
    tiles.push_back(t);
  }
  wall->set_gallery_tiles(
      std::make_shared<slint::VectorModel<crossdesk::ui::GalleryTile>>(
          std::move(tiles)));
  wall->show();
  screen.Settle();
  WritePpm(screen, directory + "/step3-gallery.ppm");
}

void RenderFileBrowser(RenderTestPlatform& platform,
                       const std::string& directory,
                       const std::string& tag,
                       bool dark_theme) {
  auto fb = crossdesk::ui::FileBrowserWindow::create();
  auto& screen = *platform.adapter;
  if (fb->window().window_handle().register_font_from_data(
          fa_solid_900_ttf, fa_solid_900_ttf_len)) {
    std::cerr << "Font Awesome registration failed\n";
  }
  fb->window().set_size(slint::LogicalSize({1100, 680}));
  fb->global<crossdesk::ui::HageTheme>().set_dark(dark_theme);
  fb->set_chinese(true);
  fb->set_connected(true);
  fb->set_transfer_ready(true);
  fb->set_local_name("YJH-公司台式机");
  fb->set_peer_name("YJH-公司笔记本");
  fb->set_local_path("C:\\Users\\admin\\Desktop");
  fb->set_local_current_path("C:\\Users\\admin\\Desktop");
  fb->set_remote_path("D:\\Projects\\HageDesk");
  fb->set_remote_current_path("D:\\Projects\\HageDesk");
  fb->set_local_status("共 6 项");
  fb->set_remote_status("共 5 项");
  fb->set_local_up(true);
  fb->set_remote_up(true);
  fb->set_local_selected(1);
  fb->set_can_upload(true);
  fb->set_can_download(true);
  fb->set_tasks_expanded(true);
  fb->set_active_task_count(1);
  fb->set_task_summary("已传输 4 个文件 · 1 个进行中");
  const bool legacy = tag == "legacy";
  fb->set_remote_legacy(legacy);
  std::vector<crossdesk::ui::BrowserFavorite> local_favorites{
      {"Desktop", "C:\\Users\\admin\\Desktop"},
      {"Downloads", "C:\\Users\\admin\\Downloads"},
      {"HageDesk 项目", "D:\\Projects\\HageDesk"},
  };
  std::vector<crossdesk::ui::BrowserFavorite> remote_favorites{
      {"HageDesk", "D:\\Projects\\HageDesk"},
      {"发布包", "D:\\Projects\\HageDesk\\builds"},
  };
  fb->set_local_favorites(std::make_shared<slint::VectorModel<crossdesk::ui::BrowserFavorite>>(
      std::move(local_favorites)));
  fb->set_remote_favorites(std::make_shared<slint::VectorModel<crossdesk::ui::BrowserFavorite>>(
      std::move(remote_favorites)));
  fb->set_local_is_favorite(true);
  fb->set_remote_is_favorite(!legacy);

  std::vector<crossdesk::ui::BrowserEntry> local_entries{
      {"release-v1.2.2", "C:\\Users\\admin\\Desktop\\release-v1.2.2", true, false, "", "2026/12/09 17:45", "文件夹", false},
      {"HageDesk-win-x64-v1.2.2.zip", "C:\\Users\\admin\\Desktop\\HageDesk-win-x64-v1.2.2.zip", false, true, "32.8 MB", "2026/12/09 17:42", "ZIP", false},
      {"design-spec.pdf", "C:\\Users\\admin\\Desktop\\design-spec.pdf", false, false, "4.2 MB", "2026/12/09 15:10", "PDF", false},
      {"logs-20261209.zip", "C:\\Users\\admin\\Desktop\\logs-20261209.zip", false, false, "1.6 MB", "2026/12/08 23:32", "ZIP", false},
      {"screenshot.png", "C:\\Users\\admin\\Desktop\\screenshot.png", false, false, "412 KB", "2026/12/08 21:15", "PNG", false},
      {"notes.md", "C:\\Users\\admin\\Desktop\\notes.md", false, false, "14 KB", "2026/12/08 19:05", "MD", false},
  };
  std::vector<crossdesk::ui::BrowserEntry> remote_entries{
      {"builds", "D:\\Projects\\HageDesk\\builds", true, false, "", "2026/12/09 16:20", "文件夹", false},
      {"configs", "D:\\Projects\\HageDesk\\configs", true, false, "", "2026/12/09 11:02", "文件夹", false},
      {"version.json", "D:\\Projects\\HageDesk\\version.json", false, false, "1.8 KB", "2026/12/09 14:30", "JSON", false},
      {"CHANGELOG.md", "D:\\Projects\\HageDesk\\CHANGELOG.md", false, false, "28 KB", "2026/12/09 14:25", "MD", false},
      {"README.md", "D:\\Projects\\HageDesk\\README.md", false, false, "12 KB", "2026/12/07 10:15", "MD", false},
  };
  std::vector<crossdesk::ui::BrowserTask> tasks{
      {1, "HageDesk-win-x64-v1.2.2.zip", "32.8 MB", "24.6 MB / 32.8 MB", "75% · 18.4 MB/s",
       "C:\\Users\\admin\\Desktop\\HageDesk-win-x64-v1.2.2.zip", "D:\\Projects\\HageDesk",
       0.75f, true, false, false, false, true, false, false, false, false, false},
      {2, "design-spec.pdf", "4.2 MB", "传输完成", "已接收",
       "D:\\Projects\\HageDesk\\design-spec.pdf", "C:\\Users\\admin\\Desktop\\design-spec.pdf",
       1.0f, false, true, false, false, false, true, false, false, false, false},
      {3, "release-v1.2.1", "100.7 MB", "传输完成", "已发送",
       "C:\\Users\\admin\\Desktop\\release-v1.2.1", "D:\\Projects\\HageDesk\\builds",
       1.0f, false, true, false, false, false, false, true, false, false, false},
      {4, "screenshot.png", "412 KB", "传输完成", "已接收",
       "D:\\Projects\\HageDesk\\screenshot.png", "C:\\Users\\admin\\Desktop\\screenshot.png",
       1.0f, false, true, false, false, false, true, false, false, false, false},
  };
  fb->set_local_entries(std::make_shared<slint::VectorModel<crossdesk::ui::BrowserEntry>>(std::move(local_entries)));
  fb->set_remote_entries(std::make_shared<slint::VectorModel<crossdesk::ui::BrowserEntry>>(std::move(remote_entries)));
  fb->set_tasks(std::make_shared<slint::VectorModel<crossdesk::ui::BrowserTask>>(std::move(tasks)));
  fb->show();
  screen.Settle();
  WritePpm(screen, directory + "/step3-file-browser-" + tag + ".ppm");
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
  RenderMainWorkspace(*backend, argv[1], "light", false);
  RenderGalleryWall(*backend, argv[1]);
  RenderFileBrowser(*backend, argv[1], "light", false);
  RenderFileBrowser(*backend, argv[1], "dark", true);
  RenderFileBrowser(*backend, argv[1], "legacy", false);
  RenderMainWorkspace(*backend, argv[1], "dark", true);
  RenderStates(*backend, argv[1], "caption", true, false);
  RenderStates(*backend, argv[1], "caption-dark", true, true);
  RenderStates(*backend, argv[1], "strip", false, false);
  return 0;
}
