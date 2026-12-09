#include "stream_titlebar.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>

#include <cmath>
#include <memory>
#include <optional>

#include "crossdesk_ui.h"

namespace crossdesk {
namespace {
constexpr UINT_PTR kTitlebarSubclassId = 1;
constexpr UINT_PTR kMainTitlebarSubclassId = 2;
// A native non-client edge makes DWM end the caption buttons at the visible
// border. Winit includes this extended frame style when sizing a no-frame window.
constexpr DWORD kCaptionEdge = WS_EX_DLGMODALFRAME;
using WeakStream = slint::ComponentWeakHandle<ui::StreamWindow>;
using WeakMain = slint::ComponentWeakHandle<ui::MainWindow>;

void ApplyImmersiveDarkMode(HWND window, bool dark) {
  if (!window) return;
  const BOOL use_dark = dark ? TRUE : FALSE;
  DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &use_dark,
                        sizeof(use_dark));
  // Fallback attribute ID for Windows 10 builds prior to 20H1 (19041).
  constexpr DWORD kDwmwaImmersiveDarkModePre20H1 = 19;
  DwmSetWindowAttribute(window, kDwmwaImmersiveDarkModePre20H1, &use_dark,
                        sizeof(use_dark));
}

slint::Color ToColor(COLORREF color) {
  return slint::Color::from_rgb_uint8(GetRValue(color), GetGValue(color), GetBValue(color));
}

COLORREF CaptionText(COLORREF background) {
  // Windows uses this weighted brightness to choose text on an accent color.
  const int brightness = 2 * GetRValue(background) + 5 * GetGValue(background) +
                         GetBValue(background);
  return brightness > 8 * 128 ? RGB(0, 0, 0) : RGB(255, 255, 255);
}

void ApplyTitlebarTheme(HWND window, const ui::StreamWindow& stream) {
  const auto& theme = stream.global<ui::WindowsTitlebarTheme>();
  HIGHCONTRASTW contrast{sizeof(contrast)};
  const bool high_contrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast),
      &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON);
  theme.set_high_contrast(high_contrast);
  const BOOL dark = !high_contrast &&
      stream.global<ui::HageTheme>().get_dark();
  theme.set_dark_mode(dark != FALSE);
  ApplyImmersiveDarkMode(window, dark != FALSE);
  if (high_contrast) {
    theme.set_active_background(ToColor(GetSysColor(COLOR_ACTIVECAPTION)));
    theme.set_active_text(ToColor(GetSysColor(COLOR_CAPTIONTEXT)));
    theme.set_inactive_background(ToColor(GetSysColor(COLOR_INACTIVECAPTION)));
    theme.set_inactive_text(ToColor(GetSysColor(COLOR_INACTIVECAPTIONTEXT)));
    theme.set_highlight(ToColor(GetSysColor(COLOR_HIGHLIGHT)));
    theme.set_highlight_text(ToColor(GetSysColor(COLOR_HIGHLIGHTTEXT)));
    return;
  }
  // HageDesk Mist Light (#eef1f8) and Obsidian Dark (#161a29) titlebar palette
  // matching HageTheme across both the main workspace and remote stream windows.
  // Always honor HageDesk's active theme instead of letting Windows light accent
  // color bleed into Dark Mode.
  const COLORREF active = dark ? RGB(22, 26, 41) : RGB(238, 241, 248);
  const COLORREF inactive = dark ? RGB(29, 34, 53) : RGB(244, 246, 251);
  const COLORREF active_text = dark ? RGB(241, 245, 255) : RGB(20, 23, 43);
  const COLORREF muted_text = dark ? RGB(148, 163, 184) : RGB(100, 108, 138);
  const COLORREF highlight = dark ? RGB(124, 131, 255) : RGB(79, 70, 229);
  theme.set_active_background(ToColor(active));
  theme.set_active_text(ToColor(active_text));
  theme.set_inactive_background(ToColor(inactive));
  theme.set_inactive_text(ToColor(muted_text));
  theme.set_highlight(ToColor(highlight));
  theme.set_highlight_text(ToColor(CaptionText(highlight)));
}

void ApplyCaptionColor(HWND window, const ui::StreamWindow& stream, bool active) {
  const auto& theme = stream.global<ui::WindowsTitlebarTheme>();
  const auto background = active ? theme.get_active_background() : theme.get_inactive_background();
  const COLORREF color = theme.get_high_contrast() ? DWMWA_COLOR_DEFAULT :
      RGB(background.red(), background.green(), background.blue());
  const HRESULT hr = DwmSetWindowAttribute(window, DWMWA_CAPTION_COLOR, &color, sizeof(color));
  (void)hr;
#ifdef DWMWA_BORDER_COLOR
  if (!theme.get_high_contrast()) {
    const COLORREF border = theme.get_dark_mode() ? RGB(38, 46, 74) : RGB(214, 220, 236);
    DwmSetWindowAttribute(window, DWMWA_BORDER_COLOR, &border, sizeof(border));
  }
#endif
  // Use Slint-drawn Windows caption buttons (outside High Contrast mode) so the
  // compact 40px HageDesk titlebar and vertically centered min/max/close buttons
  // stay seamless end-to-end on both Windows 10 and Windows 11.
  theme.set_custom_caption_buttons(!theme.get_high_contrast());
}

struct Titlebar {
  WeakStream stream;
  bool added_edge;
  int height = 0;
  UINT dpi = 0;
  DWORD frame_style = 0;
  float scale_factor = 0.0f;
};

bool AdjustForCaptionEdge(HWND window, RECT& bounds) {
  return AdjustWindowRectExForDpi(&bounds, 0, FALSE, kCaptionEdge, GetDpiForWindow(window));
}

bool SetCaptionEdge(HWND window, DWORD ex_style) {
  RECT bounds{};
  UINT flags = SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED;
  if (IsZoomed(window) || IsIconic(window)) {
    flags |= SWP_NOSIZE;
  } else if (!GetClientRect(window, &bounds) || !AdjustForCaptionEdge(window, bounds)) {
    return false;
  }
  SetLastError(ERROR_SUCCESS);
  if (!SetWindowLongW(window, GWL_EXSTYLE, ex_style | kCaptionEdge) && GetLastError()) return false;
  return SetWindowPos(window, nullptr, 0, 0, bounds.right - bounds.left,
                      bounds.bottom - bounds.top, flags);
}

bool UpdateFrame(HWND window, const ui::StreamWindow& stream, Titlebar& bar) {
  if (IsIconic(window)) return true;
  const DWORD style = GetWindowLongW(window, GWL_STYLE);
  const DWORD frame_style = style & (WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZE);
  const UINT dpi = GetDpiForWindow(window);
  const float scale = stream.window().scale_factor();
  if (dpi == bar.dpi && frame_style == bar.frame_style &&
      scale == bar.scale_factor) {
    return true;
  }
  RECT frame{};
  if ((style & WS_CAPTION) == WS_CAPTION &&
      !AdjustWindowRectExForDpi(&frame, style, FALSE,
                                GetWindowLongW(window, GWL_EXSTYLE) & ~kCaptionEdge, dpi))
    return false;
  const bool custom_buttons =
      stream.global<ui::WindowsTitlebarTheme>().get_custom_caption_buttons();
  // Compact HageDesk top bar logical height: 40px maximized and 42px restored
  // (leaves comfortable click height below the top resize border). Fullscreen
  // clears WS_CAPTION -> 0.
  constexpr double kRestoredLogicalHeight = 42.0;
  constexpr double kMaximizedLogicalHeight = 40.0;
  const int standard_height = -frame.top;
  const double effective_scale = scale > 0.0f ? static_cast<double>(scale) : (dpi / 96.0);
  const int height = standard_height > 0
      ? static_cast<int>(std::lround(
            (IsZoomed(window) ? kMaximizedLogicalHeight : kRestoredLogicalHeight) *
            effective_scale))
      : 0;
  // With custom Slint buttons, keep only a 1px DWM shadow/corner margin so
  // Windows does not paint native caption buttons over our cool-gray strip.
  MARGINS margins{0, 0, custom_buttons ? 1 : height, 0};
  if (FAILED(DwmExtendFrameIntoClientArea(window, &margins))) return false;
  bar.height = height;
  bar.dpi = dpi;
  bar.frame_style = frame_style;
  bar.scale_factor = scale;
  stream.set_windows_caption_height(height / scale);
  if (custom_buttons) {
    stream.set_windows_buttons_width(138.0f);
    return true;
  }
  RECT buttons{}, outer{}, client{};
  POINT origin{};
  if (height && SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CAPTION_BUTTON_BOUNDS,
                                               &buttons, sizeof(buttons))) &&
      buttons.right > buttons.left && GetWindowRect(window, &outer) &&
      GetClientRect(window, &client) && ClientToScreen(window, &origin)) {
    stream.set_windows_buttons_width((origin.x + client.right - outer.left - buttons.left) / scale);
  }
  return true;
}

LRESULT HitTest(HWND window, const ui::StreamWindow& stream, const Titlebar& bar,
                WPARAM wparam, LPARAM lparam) {
  const POINT screen{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
  POINT point = screen;
  RECT client{};
  if (!ScreenToClient(window, &point) || !GetClientRect(window, &client) ||
      !PtInRect(&client, point)) return HTNOWHERE;

  const bool custom_buttons =
      stream.global<ui::WindowsTitlebarTheme>().get_custom_caption_buttons();
  LRESULT result = 0;
  if (!custom_buttons && DwmDefWindowProc(window, WM_NCHITTEST, wparam, lparam, &result))
    return result;
  const float scale = stream.window().scale_factor();
  const int buttons_left = client.right - std::ceil(stream.get_windows_buttons_width() * scale);
  if (point.y < bar.height && point.x >= buttons_left) {
    if (custom_buttons) {
      // Allow outer top/right resize borders when restored, otherwise let Slint
      // handle the custom min/max/close buttons inside the client area.
      if (!IsZoomed(window)) {
        const int padding = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, bar.dpi);
        const int x = GetSystemMetricsForDpi(SM_CXSIZEFRAME, bar.dpi) + padding;
        const int y = GetSystemMetricsForDpi(SM_CYSIZEFRAME, bar.dpi) + padding;
        if (point.y < y) return point.x >= client.right - x ? HTTOPRIGHT : HTTOP;
        if (point.x >= client.right - x) return HTRIGHT;
      }
      return HTCLIENT;
    }
    // DwmDefWindowProc can decline hits on a maximized window. Use the same
    // button rectangles that Windows exposes to accessibility clients.
    TITLEBARINFOEX info{sizeof(info)};
    SendMessageW(window, WM_GETTITLEBARINFOEX, 0, reinterpret_cast<LPARAM>(&info));
    if (PtInRect(&info.rgrect[2], screen)) return HTMINBUTTON;
    if (PtInRect(&info.rgrect[3], screen)) return HTMAXBUTTON;
    if (PtInRect(&info.rgrect[5], screen)) return HTCLOSE;
  }
  if (!IsZoomed(window)) {
    const int padding = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, bar.dpi);
    const int x = GetSystemMetricsForDpi(SM_CXSIZEFRAME, bar.dpi) + padding;
    const int y = GetSystemMetricsForDpi(SM_CYSIZEFRAME, bar.dpi) + padding;
    const bool left = point.x < x, right = point.x >= client.right - x;
    if (point.y < y) return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
    if (point.y >= client.bottom - y) return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
    if (left) return HTLEFT;
    if (right) return HTRIGHT;
  }
  const int right_action_left =
      buttons_left - std::ceil(stream.get_windows_right_action_width() * scale);
  if (point.y < bar.height &&
      point.x >= std::ceil(stream.get_windows_tabs_width() * scale) &&
      point.x < right_action_left) {
    return HTCAPTION;
  }
  return HTCLIENT;
}

LRESULT CALLBACK TitlebarProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                             UINT_PTR id, DWORD_PTR data) {
  auto* bar = reinterpret_cast<Titlebar*>(data);
  if (message == WM_NCDESTROY) {
    RemoveWindowSubclass(window, TitlebarProc, id);
    delete bar;
    return DefSubclassProc(window, message, wparam, lparam);
  }
  if ((GetWindowLongW(window, GWL_STYLE) & WS_CAPTION) == WS_CAPTION) {
    if (message == WM_STYLECHANGING && static_cast<int>(wparam) == GWL_EXSTYLE) {
      // Winit rebuilds the extended style when restoring a decorated HWND.
      reinterpret_cast<STYLESTRUCT*>(lparam)->styleNew |= kCaptionEdge;
    } else if (message == WM_NCCALCSIZE && wparam && !IsZoomed(window) && !IsIconic(window)) {
      const LRESULT result = DefSubclassProc(window, message, wparam, lparam);
      RECT edge{};
      if (AdjustForCaptionEdge(window, edge)) {
        auto& client = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam)->rgrc[0];
        client.left -= edge.left;
        client.right -= edge.right;
        // Keep the client flush with the caption top. Retain the full vertical
        // frame allowance below it so restoring preserves the drawable size.
        client.bottom -= edge.bottom - edge.top;
      }
      return result;
    } else if (bar->height > 0) {
      if (message == WM_NCHITTEST) {
        if (auto stream = bar->stream.lock()) {
          const auto hit = HitTest(window, **stream, *bar, wparam, lparam);
          if (hit != HTNOWHERE) return hit;
        }
        // The outer resize border belongs to Windows, including beside Close.
        return DefSubclassProc(window, message, wparam, lparam);
      }
      bool custom_buttons = false;
      if (auto stream = bar->stream.lock()) {
        custom_buttons = (**stream).global<ui::WindowsTitlebarTheme>().get_custom_caption_buttons();
      }
      LRESULT result = 0;
      if (!custom_buttons && DwmDefWindowProc(window, message, wparam, lparam, &result))
        return result;
    }
  }
  switch (message) {
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
    case WM_SYSCOLORCHANGE:
    case WM_DWMCOLORIZATIONCOLORCHANGED:
    case WM_DWMCOMPOSITIONCHANGED:
      if (auto stream = bar->stream.lock()) {
        ApplyTitlebarTheme(window, **stream);
        ApplyCaptionColor(window, **stream, GetActiveWindow() == window);
        bar->frame_style = ~DWORD{0};
      }
      break;
    case WM_ACTIVATE:
      if (auto stream = bar->stream.lock())
        ApplyCaptionColor(window, **stream, LOWORD(wparam) != WA_INACTIVE);
      break;
  }
  return DefSubclassProc(window, message, wparam, lparam);
}

void ResetCaptionFrame(HWND window) {
  DWORD_PTR data = 0;
  if (!GetWindowSubclass(window, TitlebarProc, kTitlebarSubclassId, &data) ||
      !RemoveWindowSubclass(window, TitlebarProc, kTitlebarSubclassId)) return;
  std::unique_ptr<Titlebar> bar(reinterpret_cast<Titlebar*>(data));
  if (bar->added_edge)
    SetWindowLongW(window, GWL_EXSTYLE, GetWindowLongW(window, GWL_EXSTYLE) & ~kCaptionEdge);
  MARGINS reset{};
  DwmExtendFrameIntoClientArea(window, &reset);
  SetWindowPos(window, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}
}  // namespace

bool ConfigureWindowsStreamTitlebar(const slint::ComponentHandle<ui::StreamWindow>& stream) {
  const HWND window = stream->window().win32_hwnd();
  if (!window) return false;
  DWORD_PTR data = 0;
  if (!GetWindowSubclass(window, TitlebarProc, kTitlebarSubclassId, &data)) {
    if (IsIconic(window) || (GetWindowLongW(window, GWL_STYLE) & WS_CAPTION) != WS_CAPTION)
      return true;
    const DWORD ex_style = GetWindowLongW(window, GWL_EXSTYLE);
    auto bar = std::make_unique<Titlebar>(Titlebar{WeakStream(stream), !(ex_style & kCaptionEdge)});
    data = reinterpret_cast<DWORD_PTR>(bar.get());
    if (!SetWindowSubclass(window, TitlebarProc, kTitlebarSubclassId, data)) return false;
    bar.release();  // The subclass owns its state until WM_NCDESTROY.
    if (!SetCaptionEdge(window, ex_style)) {
      ResetCaptionFrame(window);
      return false;
    }
    ApplyTitlebarTheme(window, *stream);
    ApplyCaptionColor(window, *stream, GetActiveWindow() == window);
  }
  auto* bar = reinterpret_cast<Titlebar*>(data);
  if (UpdateFrame(window, *stream, *bar)) return true;
  ResetCaptionFrame(window);
  return false;
}

void RefreshWindowsStreamTitlebarTheme(const slint::ComponentHandle<ui::StreamWindow>& stream) {
  const HWND window = stream->window().win32_hwnd();
  if (!window) return;
  ApplyTitlebarTheme(window, *stream);
  ApplyCaptionColor(window, *stream, GetActiveWindow() == window);
  SetWindowPos(window, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                   SWP_FRAMECHANGED);
  RedrawWindow(window, nullptr, nullptr,
               RDW_FRAME | RDW_INVALIDATE | RDW_UPDATENOW);
}

namespace {

struct MainTitlebar {
  WeakMain main;
  bool added_edge;
  int height = 0;
  UINT dpi = 0;
  DWORD frame_style = 0;
  float scale_factor = 0.0f;
};

void ApplyMainWindowDwmTheme(HWND window, const ui::MainWindow& main) {
  if (!window) return;
  const bool dark = main.global<ui::HageTheme>().get_dark();
  ApplyImmersiveDarkMode(window, dark);
  const COLORREF caption = dark ? RGB(14, 17, 27) : RGB(245, 246, 252);
  DwmSetWindowAttribute(window, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
#ifdef DWMWA_TEXT_COLOR
  const COLORREF text = dark ? RGB(241, 245, 255) : RGB(20, 23, 43);
  DwmSetWindowAttribute(window, DWMWA_TEXT_COLOR, &text, sizeof(text));
#endif
#ifdef DWMWA_BORDER_COLOR
  const COLORREF border = dark ? RGB(38, 46, 74) : RGB(220, 225, 238);
  DwmSetWindowAttribute(window, DWMWA_BORDER_COLOR, &border, sizeof(border));
#endif
}

bool UpdateMainFrame(HWND window, const ui::MainWindow& main, MainTitlebar& bar) {
  if (IsIconic(window)) return true;
  main.set_hage_window_maximized(IsZoomed(window) != FALSE);
  const DWORD style = GetWindowLongW(window, GWL_STYLE);
  const DWORD frame_style = style & (WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZE);
  const UINT dpi = GetDpiForWindow(window);
  const float scale = main.window().scale_factor();
  if (dpi == bar.dpi && frame_style == bar.frame_style &&
      scale == bar.scale_factor) {
    return true;
  }
  constexpr double kLogicalCaptionHeight = 46.0;
  const double effective_scale = scale > 0.0f ? static_cast<double>(scale) : (dpi / 96.0);
  const int height = static_cast<int>(std::lround(kLogicalCaptionHeight * effective_scale));
  MARGINS margins{0, 0, 1, 0};
  if (FAILED(DwmExtendFrameIntoClientArea(window, &margins))) return false;
  bar.height = height;
  bar.dpi = dpi;
  bar.frame_style = frame_style;
  bar.scale_factor = scale;
  main.set_hage_caption_height(static_cast<float>(kLogicalCaptionHeight));
  return true;
}

LRESULT MainHitTest(HWND window, const ui::MainWindow& main, const MainTitlebar& bar,
                    LPARAM lparam) {
  const POINT screen{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
  POINT point = screen;
  RECT client{};
  if (!ScreenToClient(window, &point) || !GetClientRect(window, &client) ||
      !PtInRect(&client, point)) {
    return HTNOWHERE;
  }
  if (!IsZoomed(window)) {
    const int padding = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, bar.dpi);
    const int x = GetSystemMetricsForDpi(SM_CXSIZEFRAME, bar.dpi) + padding;
    const int y = GetSystemMetricsForDpi(SM_CYSIZEFRAME, bar.dpi) + padding;
    const bool left = point.x < x;
    const bool right = point.x >= client.right - x;
    if (point.y < y) return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
    if (point.y >= client.bottom - y) {
      return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
    }
    if (left) return HTLEFT;
    if (right) return HTRIGHT;
  }
  if (!main.get_hage_modal_blocking() && point.y < bar.height) {
    const float scale = main.window().scale_factor();
    const double eff = scale > 0.0f ? static_cast<double>(scale) : (bar.dpi / 96.0);
    const int left_end = static_cast<int>(std::ceil(main.get_hage_caption_left_width() * eff));
    const int right_start =
        client.right - static_cast<int>(std::ceil(main.get_hage_caption_right_width() * eff));
    if (point.x >= left_end && point.x < right_start) {
      return HTCAPTION;
    }
  }
  return HTCLIENT;
}

LRESULT CALLBACK MainTitlebarProc(HWND window, UINT message, WPARAM wparam,
                                  LPARAM lparam, UINT_PTR id, DWORD_PTR data) {
  auto* bar = reinterpret_cast<MainTitlebar*>(data);
  if (message == WM_NCDESTROY) {
    RemoveWindowSubclass(window, MainTitlebarProc, id);
    delete bar;
    return DefSubclassProc(window, message, wparam, lparam);
  }
  const bool has_caption = (GetWindowLongW(window, GWL_STYLE) & WS_CAPTION) == WS_CAPTION;
  if (has_caption && message == WM_STYLECHANGING && static_cast<int>(wparam) == GWL_EXSTYLE) {
    reinterpret_cast<STYLESTRUCT*>(lparam)->styleNew |= kCaptionEdge;
  } else if (has_caption && message == WM_NCCALCSIZE && wparam && !IsZoomed(window) && !IsIconic(window)) {
    const LRESULT result = DefSubclassProc(window, message, wparam, lparam);
    RECT edge{};
    if (AdjustForCaptionEdge(window, edge)) {
      auto& client = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam)->rgrc[0];
      client.left -= edge.left;
      client.right -= edge.right;
      client.bottom -= edge.bottom - edge.top;
    }
    return result;
  } else if (bar->height > 0 && message == WM_NCHITTEST) {
    if (auto main = bar->main.lock()) {
      const auto hit = MainHitTest(window, **main, *bar, lparam);
      if (hit != HTNOWHERE) return hit;
    }
    return DefSubclassProc(window, message, wparam, lparam);
  }
  switch (message) {
    case WM_SIZE:
      if (auto main = bar->main.lock()) {
        (**main).set_hage_window_maximized(IsZoomed(window) != FALSE);
      }
      break;
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
    case WM_SYSCOLORCHANGE:
    case WM_DWMCOLORIZATIONCOLORCHANGED:
    case WM_DWMCOMPOSITIONCHANGED:
      if (auto main = bar->main.lock()) {
        ApplyMainWindowDwmTheme(window, **main);
        bar->frame_style = ~DWORD{0};
      }
      break;
  }
  return DefSubclassProc(window, message, wparam, lparam);
}

void ResetMainCaptionFrame(HWND window) {
  DWORD_PTR data = 0;
  if (!GetWindowSubclass(window, MainTitlebarProc, kMainTitlebarSubclassId, &data) ||
      !RemoveWindowSubclass(window, MainTitlebarProc, kMainTitlebarSubclassId)) {
    return;
  }
  std::unique_ptr<MainTitlebar> bar(reinterpret_cast<MainTitlebar*>(data));
  if (bar->added_edge) {
    SetWindowLongW(window, GWL_EXSTYLE, GetWindowLongW(window, GWL_EXSTYLE) & ~kCaptionEdge);
  }
  MARGINS reset{};
  DwmExtendFrameIntoClientArea(window, &reset);
  SetWindowPos(window, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                   SWP_FRAMECHANGED);
}

}  // namespace

bool ConfigureWindowsMainTitlebar(const slint::ComponentHandle<ui::MainWindow>& main) {
  const HWND window = main->window().win32_hwnd();
  if (!window) return false;
  DWORD_PTR data = 0;
  if (!GetWindowSubclass(window, MainTitlebarProc, kMainTitlebarSubclassId, &data)) {
    if (IsIconic(window)) {
      return true;
    }
    const DWORD style = GetWindowLongW(window, GWL_STYLE);
    const bool has_caption = (style & WS_CAPTION) == WS_CAPTION;
    const DWORD ex_style = GetWindowLongW(window, GWL_EXSTYLE);
    auto bar = std::make_unique<MainTitlebar>(
        MainTitlebar{WeakMain(main), has_caption && !(ex_style & kCaptionEdge)});
    data = reinterpret_cast<DWORD_PTR>(bar.get());
    if (!SetWindowSubclass(window, MainTitlebarProc, kMainTitlebarSubclassId, data)) {
      return false;
    }
    bar.release();
    if (has_caption && !SetCaptionEdge(window, ex_style)) {
      ResetMainCaptionFrame(window);
      return false;
    }
    ApplyMainWindowDwmTheme(window, *main);
  }
  auto* bar = reinterpret_cast<MainTitlebar*>(data);
  if (UpdateMainFrame(window, *main, *bar)) return true;
  ResetMainCaptionFrame(window);
  return false;
}

void RefreshWindowsMainTitlebarTheme(const slint::ComponentHandle<ui::MainWindow>& main) {
  const HWND window = main->window().win32_hwnd();
  if (!window) return;
  ApplyMainWindowDwmTheme(window, *main);
  SetWindowPos(window, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                   SWP_FRAMECHANGED);
  RedrawWindow(window, nullptr, nullptr,
               RDW_FRAME | RDW_INVALIDATE | RDW_UPDATENOW);
}
}  // namespace crossdesk
