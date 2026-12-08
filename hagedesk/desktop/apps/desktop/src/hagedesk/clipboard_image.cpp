#include "clipboard_image.h"

#include <nlohmann/json.hpp>

#include <cstring>

#ifdef _WIN32
#include <windows.h>
#endif

#include "rd_log.h"
#include "terminal_service.h"

namespace hagedesk {

using json = nlohmann::json;

std::optional<ClipboardImagePayload> ReadLocalClipboardImage() {
#ifdef _WIN32
  const UINT png_fmt = RegisterClipboardFormatW(L"PNG");
  const bool has_png = (png_fmt != 0 && IsClipboardFormatAvailable(png_fmt));
  const bool has_dib = (IsClipboardFormatAvailable(CF_DIB) != FALSE);
  if (!has_png && !has_dib) return std::nullopt;
  if (!OpenClipboard(nullptr)) return std::nullopt;

  std::optional<ClipboardImagePayload> result;
  auto grab = [&](UINT fmt, const char* name) {
    HANDLE h = GetClipboardData(fmt);
    if (!h) return;
    const SIZE_T sz = GlobalSize(h);
    if (sz == 0 || sz > kMaxClipboardImageBytes) return;
    const void* ptr = GlobalLock(h);
    if (!ptr) return;
    ClipboardImagePayload p;
    p.format = name;
    p.bytes.resize(sz);
    std::memcpy(p.bytes.data(), ptr, sz);
    GlobalUnlock(h);
    result = std::move(p);
  };

  if (has_png) grab(png_fmt, "png");
  if (!result && has_dib) grab(CF_DIB, "dib");
  CloseClipboard();
  return result;
#else
  return std::nullopt;
#endif
}

bool WriteLocalClipboardImage(const ClipboardImagePayload& payload) {
#ifdef _WIN32
  if (payload.bytes.empty() || payload.bytes.size() > kMaxClipboardImageBytes) {
    return false;
  }
  UINT fmt = CF_DIB;
  if (payload.format == "png") {
    fmt = RegisterClipboardFormatW(L"PNG");
    if (fmt == 0) return false;
  } else if (payload.format != "dib") {
    return false;
  }
  HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, payload.bytes.size());
  if (!mem) return false;
  void* dst = GlobalLock(mem);
  if (!dst) {
    GlobalFree(mem);
    return false;
  }
  std::memcpy(dst, payload.bytes.data(), payload.bytes.size());
  GlobalUnlock(mem);

  if (!OpenClipboard(nullptr)) {
    GlobalFree(mem);
    return false;
  }
  const bool ok = (EmptyClipboard() != FALSE) &&
                  (SetClipboardData(fmt, mem) != nullptr);
  if (!ok) GlobalFree(mem);
  CloseClipboard();
  return ok;
#else
  (void)payload;
  return false;
#endif
}

std::string EncodeClipboardImageFrame(const ClipboardImagePayload& payload) {
  if (payload.bytes.empty() || payload.bytes.size() > kMaxClipboardImageBytes) {
    return {};
  }
  const json j = {
      {"type", "hage_clipboard_image"},
      {"format", payload.format},
      {"data_b64", Base64EncodeBytes(payload.bytes.data(), payload.bytes.size())},
  };
  return j.dump();
}

std::optional<ClipboardImagePayload> DecodeClipboardImageFrame(
    const std::string& json_payload) {
  const auto j = json::parse(json_payload, nullptr, false);
  if (!j.is_object() ||
      j.value("type", std::string()) != "hage_clipboard_image") {
    return std::nullopt;
  }
  const std::string fmt = j.value("format", std::string());
  if (fmt != "png" && fmt != "dib") return std::nullopt;
  auto bytes = Base64DecodeBytes(j.value("data_b64", std::string()));
  if (bytes.empty() || bytes.size() > kMaxClipboardImageBytes) {
    return std::nullopt;
  }
  return ClipboardImagePayload{fmt, std::move(bytes)};
}

}  // namespace hagedesk
