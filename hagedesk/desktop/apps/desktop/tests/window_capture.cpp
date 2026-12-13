#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

struct Options {
  HWND window = nullptr;
  DWORD expected_pid = 0;
  bool client_only = false;
  std::filesystem::path output;
};

bool ParseUnsigned(const char* text, uint64_t& value) {
  if (!text || !*text) return false;
  char* end = nullptr;
  value = std::strtoull(text, &end, 0);
  return end && *end == '\0';
}

bool ParseOptions(int argc, char** argv, Options& options) {
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--client") {
      options.client_only = true;
    } else if (argument == "--hwnd" && i + 1 < argc) {
      uint64_t value = 0;
      if (!ParseUnsigned(argv[++i], value) || !value) return false;
      options.window = reinterpret_cast<HWND>(static_cast<uintptr_t>(value));
    } else if (argument == "--pid" && i + 1 < argc) {
      uint64_t value = 0;
      if (!ParseUnsigned(argv[++i], value) || !value || value > UINT32_MAX)
        return false;
      options.expected_pid = static_cast<DWORD>(value);
    } else if (argument == "--out" && i + 1 < argc) {
      options.output = argv[++i];
    } else {
      return false;
    }
  }
  return options.window && !options.output.empty();
}

bool Capture(const Options& options, std::vector<uint8_t>& rgb, RECT& bounds,
             DWORD& pid, UINT& dpi) {
  if (!IsWindow(options.window) || !IsWindowVisible(options.window) ||
      IsIconic(options.window)) {
    return false;
  }
  GetWindowThreadProcessId(options.window, &pid);
  if (options.expected_pid && pid != options.expected_pid) return false;

  if (options.client_only) {
    if (!GetClientRect(options.window, &bounds)) return false;
    POINT origin{0, 0};
    if (!ClientToScreen(options.window, &origin)) return false;
    OffsetRect(&bounds, origin.x, origin.y);
  } else if (!GetWindowRect(options.window, &bounds)) {
    return false;
  }
  const int width = static_cast<int>(bounds.right - bounds.left);
  const int height = static_cast<int>(bounds.bottom - bounds.top);
  if (width <= 0 || height <= 0) return false;

  HDC screen = GetDC(nullptr);
  if (!screen) return false;
  HDC memory = CreateCompatibleDC(screen);
  if (!memory) {
    ReleaseDC(nullptr, screen);
    return false;
  }
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(info.bmiHeader);
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = -height;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  void* pixels = nullptr;
  HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels,
                                    nullptr, 0);
  if (!bitmap || !pixels) {
    if (bitmap) DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return false;
  }
  HGDIOBJ previous = SelectObject(memory, bitmap);
  const bool copied = BitBlt(memory, 0, 0, width, height, screen, bounds.left,
                             bounds.top, SRCCOPY | CAPTUREBLT) != 0;
  SelectObject(memory, previous);
  if (copied) {
    const auto* bgra = static_cast<const uint8_t*>(pixels);
    rgb.resize(static_cast<size_t>(width) * height * 3);
    for (size_t source = 0, destination = 0; destination < rgb.size();
         source += 4, destination += 3) {
      rgb[destination] = bgra[source + 2];
      rgb[destination + 1] = bgra[source + 1];
      rgb[destination + 2] = bgra[source];
    }
  }
  DeleteObject(bitmap);
  DeleteDC(memory);
  ReleaseDC(nullptr, screen);
  dpi = copied ? GetDpiForWindow(options.window) : 0;
  return copied;
}

}  // namespace

int main(int argc, char** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  Options options;
  if (!ParseOptions(argc, argv, options)) {
    std::cerr << "usage: hagedesk_window_capture --hwnd <id> --out <file.ppm>"
                 " [--pid <pid>] [--client]\n";
    return 2;
  }

  std::vector<uint8_t> rgb;
  RECT bounds{};
  DWORD pid = 0;
  UINT dpi = 0;
  if (!Capture(options, rgb, bounds, pid, dpi)) {
    std::cerr << "capture failed; require a visible, non-minimized window";
    if (options.expected_pid) std::cerr << " owned by pid " << options.expected_pid;
    std::cerr << '\n';
    return 1;
  }
  std::ofstream output(options.output, std::ios::binary | std::ios::trunc);
  if (!output) return 1;
  const int width = static_cast<int>(bounds.right - bounds.left);
  const int height = static_cast<int>(bounds.bottom - bounds.top);
  output << "P6\n" << width << ' ' << height << "\n255\n";
  output.write(reinterpret_cast<const char*>(rgb.data()), rgb.size());
  output.close();
  if (!output) return 1;

  std::cout << "WINDOW_CAPTURE hwnd="
            << reinterpret_cast<uintptr_t>(options.window) << " pid=" << pid
            << " dpi=" << dpi << " left=" << bounds.left << " top=" << bounds.top
            << " width=" << width << " height=" << height
            << " client=" << (options.client_only ? 1 : 0) << " output="
            << options.output.string() << '\n';
  return 0;
}
