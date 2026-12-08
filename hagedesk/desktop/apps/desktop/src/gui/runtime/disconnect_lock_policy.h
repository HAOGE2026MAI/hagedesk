/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DISCONNECT_LOCK_POLICY_H_
#define _DISCONNECT_LOCK_POLICY_H_

#include <chrono>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

namespace crossdesk {

// Guarded by GuiRuntime's connection_status_mutex_. Only incoming sessions
// that reached Connected can request a lock; terminal callbacks may repeat.
// Unexpected network drops (e.g. ICE failure during controller IP switch)
// receive a 20-second reconnect grace period so auto-reconnect can resume
// without abruptly locking the remote desktop.
class DisconnectLockPolicy {
 public:
  static constexpr auto kUnexpectedDisconnectGrace = std::chrono::seconds(20);

  void Connected(const std::string& remote_id) {
    controllers_.insert(remote_id);
    pending_ = false;
    lock_deadline_.reset();
  }

  void Disconnected(const std::string& remote_id, bool enabled,
                    bool unexpected_drop = false) {
    if (controllers_.erase(remote_id) && controllers_.empty() && enabled) {
      pending_ = true;
      const auto now = std::chrono::steady_clock::now();
      lock_deadline_ = unexpected_drop ? now + kUnexpectedDisconnectGrace : now;
    }
  }

  bool TakeRequest(bool enabled) {
    if (!pending_ || !enabled || !controllers_.empty()) {
      if (!enabled) {
        pending_ = false;
        lock_deadline_.reset();
      }
      return false;
    }
    if (lock_deadline_.has_value() &&
        std::chrono::steady_clock::now() < *lock_deadline_) {
      return false;
    }
    pending_ = false;
    lock_deadline_.reset();
    return true;
  }

 private:
  std::unordered_set<std::string> controllers_;
  bool pending_ = false;
  std::optional<std::chrono::steady_clock::time_point> lock_deadline_;
};

}  // namespace crossdesk

#endif
