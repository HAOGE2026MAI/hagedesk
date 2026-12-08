#ifndef _HAGEDESK_PERMISSIONS_GUARD_H_
#define _HAGEDESK_PERMISSIONS_GUARD_H_

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace hagedesk {

// 8-flag fine-grained session permission mask enforced on the host side.
enum PermissionFlag : uint32_t {
  kPermKeyboardMouse = 1u << 0,
  kPermClipboard     = 1u << 1,
  kPermAudio         = 1u << 2,
  kPermFileTransfer  = 1u << 3,
  kPermRestartPower  = 1u << 4,
  kPermRecording     = 1u << 5,
  kPermBlockInput    = 1u << 6,
  kPermPrivacyScreen = 1u << 7,
  kPermAll           = 0xFFu,
  kPermViewOnly      = kPermAudio,
};

class SessionPermissionsGuard {
 public:
  // Host-authoritative setter (local host UI/policy only — never from wire).
  void SetMask(const std::string& remote_id, uint32_t mask) {
    std::lock_guard<std::mutex> lock(mutex_);
    masks_[remote_id] = mask & kPermAll;
  }

  // Monotonic restriction usable for controller-requested voluntary downgrade
  // (e.g. view-only mode). Can only clear bits, never escalate permissions.
  void RestrictMask(const std::string& remote_id, uint32_t requested_mask) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = masks_.find(remote_id);
    const uint32_t current = (it == masks_.end()) ? kPermAll : it->second;
    masks_[remote_id] = current & (requested_mask & kPermAll);
  }

  uint32_t GetMask(const std::string& remote_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = masks_.find(remote_id);
    return it == masks_.end() ? kPermAll : it->second;
  }

  bool Allows(const std::string& remote_id, PermissionFlag flag) const {
    return (GetMask(remote_id) & static_cast<uint32_t>(flag)) != 0;
  }

  void Clear(const std::string& remote_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    masks_.erase(remote_id);
  }

 private:
  mutable std::mutex mutex_;
  std::unordered_map<std::string, uint32_t> masks_;
};

}  // namespace hagedesk

#endif
