#ifndef _HAGEDESK_CLIPBOARD_IMAGE_H_
#define _HAGEDESK_CLIPBOARD_IMAGE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace hagedesk {

struct ClipboardImagePayload {
  std::string format;  // "png" or "dib"
  std::vector<uint8_t> bytes;
};

// Maximum image clipboard payload synced across data channel (8 MiB).
inline constexpr size_t kMaxClipboardImageBytes = 8 * 1024 * 1024;

// Reads image from local OS clipboard (Windows: PNG registered format or CF_DIB).
std::optional<ClipboardImagePayload> ReadLocalClipboardImage();

// Writes image into local OS clipboard (Windows: PNG registered format or CF_DIB).
bool WriteLocalClipboardImage(const ClipboardImagePayload& payload);

// Serializes/deserializes `{"type":"hage_clipboard_image", ...}` JSON envelope.
std::string EncodeClipboardImageFrame(const ClipboardImagePayload& payload);
std::optional<ClipboardImagePayload> DecodeClipboardImageFrame(
    const std::string& json_payload);

}  // namespace hagedesk

#endif
