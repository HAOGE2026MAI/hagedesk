#include <SDL3/SDL_timer.h>

#include "runtime/peer_event_handler.h"

#include <app_version.h>
#include <display_stream_id.h>
#include <remote_action.h>
#include <stream_names.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "device_controller.h"
#include "file_transfer.h"
#include "localization.h"
#include "filesystem_utf8.h"
#include "platform.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"
#include "hagedesk/clipboard_image.h"
#include "hagedesk/terminal_service.h"
#include "screen_capturer.h"
#include "web_clipboard_protocol.h"
#ifdef __OHOS__
#include "platform/harmony/input/system_shortcuts.h"
#endif

#if _WIN32
#include <shellapi.h>
#include "desktop_transition_policy.h"
#include "interactive_desktop.h"
#include "service_host.h"
#include "session_helper_shared.h"
#include "unattended_config.h"
#endif

namespace crossdesk {

namespace {
#if _WIN32
constexpr uint32_t kSecureDesktopInputLogIntervalMs = 2000;

bool BuildAbsoluteMousePosition(const std::vector<DisplayInfo> &displays,
                                int display_index, float normalized_x,
                                float normalized_y, int *absolute_x_out,
                                int *absolute_y_out) {
  if (absolute_x_out == nullptr || absolute_y_out == nullptr ||
      display_index < 0 || display_index >= static_cast<int>(displays.size())) {
    return false;
  }

  const DisplayInfo &display = displays[display_index];
  if (display.width <= 0 || display.height <= 0) {
    return false;
  }

  const float clamped_x = std::clamp(normalized_x, 0.0f, 1.0f);
  const float clamped_y = std::clamp(normalized_y, 0.0f, 1.0f);
  *absolute_x_out = static_cast<int>(clamped_x * display.width) + display.left;
  *absolute_y_out = static_cast<int>(clamped_y * display.height) + display.top;
  return true;
}

void LogSecureDesktopInputBlocked(uint32_t *last_tick, const char *side,
                                  const char *stage) {
  if (last_tick == nullptr) {
    return;
  }

  const uint32_t now = static_cast<uint32_t>(SDL_GetTicks());
  if (*last_tick != 0 && now - *last_tick < kSecureDesktopInputLogIntervalMs) {
    return;
  }

  *last_tick = now;
  LOG_WARN("{} secure-desktop input blocked, stage={}, normal SendInput path "
           "cannot drive the Windows password UI",
           side != nullptr ? side : "unknown", stage != nullptr ? stage : "");
}

#endif

} // namespace

bool PeerEventHandler::QueueEarlyData(const char* data, size_t size,
                                      const char* label, size_t label_size) {
  if (!direct_bound_) return false;
  auto session = direct_.lock();
  if (!session || session->closing) return true;
  std::lock_guard lock(early_data_mutex_);
  if (session->authorized) return false;
  // Keep bounded reliable metadata until the manager commits Connected. Mouse,
  // keyboard, clipboard and files never enter this pre-authorization queue.
  if (std::string_view(label, label_size) != owner_.control_data_label_)
    return true;
  if (size > 8192 || early_data_.size() >= 16 ||
      early_data_bytes_ + size > 65536) {
    session->failed = true;
    return true;
  }
  early_data_bytes_ += size;
  early_data_.emplace_back(data, size);
  return true;
}
void PeerEventHandler::FlushEarlyData() {
  std::vector<std::string> queued;
  {
    std::lock_guard lock(early_data_mutex_);
    queued.swap(early_data_);
    early_data_bytes_ = 0;
  }
  const auto session = direct_.lock();
  if (!session || !session->authorized || session->closing) return;
  const auto& label = owner_.control_data_label_;
  for (const auto& data : queued)
    OnReceiveDataBuffer(data.data(), data.size(), session->remote_id.data(),
                        session->remote_id.size(), label.data(), label.size(),
                        this);
}

void PeerEventHandler::OnReceiveDataBuffer(
    const char *data, size_t size, const char *user_id, size_t user_id_size,
    const char *src_id, size_t src_id_size, void *user_data) {
  auto *handler = static_cast<PeerEventHandler *>(user_data);
  if (!handler) return;
  auto callback = handler->EnterCallback();
  if (!callback || handler->QueueEarlyData(data, size, src_id, src_id_size) ||
      !handler->DataAllowed())
    return;
  GuiRuntime* runtime = &handler->owner_;

  std::string source_id = std::string(src_id, src_id_size);
  const auto remote_id = handler->ConnectionKey(user_id, user_id_size);
  if (source_id == runtime->control_data_label_ &&
      runtime->HandleDeviceTrustMessage(remote_id, handler, data, size)) return;
  const auto viewer = runtime->FindRemoteSession(remote_id);
  if (viewer && viewer->peer_events_.get() != handler) return;
  if (!viewer) {
    const bool trusted = runtime->TrustedControllerAllowed(remote_id);
#ifdef _WIN32
    if (runtime->unattended_host_ &&
        runtime->ForwardUserSessionData(remote_id, source_id, data, size, trusted)) return;
#endif
    if (!trusted) return;
  }
  // The service-owned host runs as SYSTEM. Do not expose filesystem or
  // clipboard operations in that security context.
  if (runtime->unattended_host_ &&
      (source_id == runtime->file_label_ ||
       source_id == runtime->file_feedback_label_ ||
       source_id == runtime->clipboard_label_ ||
       source_id == kClipboardFilesStream ||
       source_id == web_clipboard::kStream))
    return;
  // MiniRTC reports the browser's reliable control channel as data-stream.
  if (source_id == runtime->control_data_label_ || source_id == kWebControlStream) {
    if (!viewer && !runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermFileTransfer)) {
      // Allow non-file-browser control frames to continue below, but block file_browser ops.
      const std::string_view sv(data, size);
      if (sv.find("\"file_browser\"") != std::string_view::npos) return;
    }
    if (runtime->transfers_.HandleBrowser(data, size, handler, remote_id)) return;
  }
  if (source_id == web_clipboard::kStream) {
    if (!viewer && !runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermClipboard)) {
      return;
    }
    runtime->clipboard_.ReceiveWeb(
        data, size, remote_id, handler);
    return;
  }
  if (source_id == kClipboardFilesStream) {
    if (!viewer &&
        (!runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermClipboard) ||
         !runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermFileTransfer))) {
      return;
    }
    runtime->clipboard_.ReceiveFiles(data, size, remote_id, handler);
    return;
  }
  if (source_id == runtime->file_label_) {
    if (!viewer && !runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermFileTransfer)) {
      return;
    }
    runtime->transfers_.Receive(data, size, handler, remote_id);
    return;
  } else if (source_id == runtime->clipboard_label_) {
    if (!viewer && !runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermClipboard)) {
      return;
    }
    runtime->clipboard_.ReceiveNativeText(data, size, remote_id, *handler, viewer);
    return;
  } else if (source_id == runtime->file_feedback_label_) {
    runtime->transfers_.HandleAck(data, size, handler, remote_id);
    return;
  }

  const std::string wire_id = handler->WireId(remote_id);
  MiniRtcPeerPtr* bound_peer =
      handler->IsDirect() ? handler->DirectPeer() : runtime->peer_;
  std::string json_str(data, size);
  if (json_str.find("\"automation\"") != std::string::npos) {
    const auto request = nlohmann::json::parse(json_str, nullptr, false);
    if (request.is_object() && request.value("type", nlohmann::json{}) == "automation") {
      if (!viewer && source_id == runtime->control_data_label_ &&
          runtime->IsAuthorizedController(remote_id)) {
        const std::string method = request.value("method", std::string{});
        bool perm_ok = true;
        if (method == "input" || method == "desktop") {
          perm_ok = runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermKeyboardMouse);
        } else if (method == "system") {
          const std::string op =
              request.contains("arguments") && request["arguments"].is_object()
                  ? request["arguments"].value("operation", std::string{})
                  : std::string{};
          if (op != "status") {
            perm_ok = runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermRestartPower) &&
                      runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermKeyboardMouse);
          }
        }
        if (perm_ok) {
          runtime->HandleAutomation(remote_id, request);
        }
      }
      return;
    }
  }
  if (json_str.find("\"hage_terminal\"") != std::string::npos) {
    if (source_id == runtime->control_data_label_) {
      const auto msg = nlohmann::json::parse(json_str, nullptr, false);
      if (msg.is_object() && msg.value("type", std::string()) == "hage_terminal") {
        const std::string op = msg.value("op", std::string());
        if (viewer) {
          if (op == "output" || op == "opened" || op == "exit" || op == "error") {
            std::string chunk;
            std::string b64;
            if (msg.contains("data_b64") && msg["data_b64"].is_string()) {
              b64 = msg["data_b64"].get<std::string>();
            } else if (msg.contains("data") && msg["data"].is_string()) {
              b64 = msg["data"].get<std::string>();
            }
            if (op == "error") {
              std::string err_text = msg.value("error", std::string());
              if (err_text.empty() && !b64.empty()) {
                auto raw = hagedesk::Base64DecodeBytes(b64);
                err_text.assign(raw.begin(), raw.end());
              }
              chunk = "\n[终端错误: " +
                      (err_text.empty() ? std::string("unknown") : err_text) +
                      "]\n";
            } else if (!b64.empty()) {
              auto raw = hagedesk::Base64DecodeBytes(b64);
              chunk.assign(raw.begin(), raw.end());
            } else if (op == "opened") {
              chunk = "[HageDesk ConPTY 已连接]\n";
            } else if (op == "exit") {
              chunk = "\n[终端进程已退出，exit_code=" +
                      std::to_string(msg.value("exit_code", 0)) + "]\n";
            }
            if (!chunk.empty()) {
              std::lock_guard<std::mutex> tlock(viewer->terminal_mutex_);
              viewer->terminal_output_.append(chunk);
              if (viewer->terminal_output_.size() > 65536) {
                viewer->terminal_output_.erase(0, viewer->terminal_output_.size() - 65536);
              }
              viewer->terminal_revision_.fetch_add(1, std::memory_order_relaxed);
            }
          }
        } else if (!runtime->unattended_host_ &&
                   runtime->IsAuthorizedController(remote_id) &&
                   runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermKeyboardMouse)) {
          runtime->terminal_service_.HandleHostMessage(remote_id, json_str);
        }
        return;
      }
    }
  }
  if (json_str.find("\"hage_tunnel\"") != std::string::npos) {
    if (source_id == runtime->control_data_label_) {
      if (viewer) {
        // Controller sessions never accept inbound op="open" (prevents reverse SSRF).
        if (runtime->port_forward_mux_.HandleFrame(remote_id, json_str, false)) {
          return;
        }
      } else if (!runtime->unattended_host_ &&
                 runtime->IsAuthorizedController(remote_id) &&
                 runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermKeyboardMouse)) {
        if (runtime->port_forward_mux_.HandleFrame(remote_id, json_str, true)) {
          return;
        }
      } else {
        return;
      }
    }
  }
  if (json_str.find("\"hage_clipboard_image\"") != std::string::npos) {
    if (source_id == runtime->control_data_label_ &&
        !runtime->unattended_host_ &&
        runtime->config_center_ && runtime->config_center_->IsClipboardSyncEnabled()) {
      const bool allowed = viewer
          ? viewer->clipboard_sync_enabled_.load()
          : (runtime->IsAuthorizedController(remote_id) &&
             runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermClipboard));
      if (allowed) {
        if (auto img = hagedesk::DecodeClipboardImageFrame(json_str)) {
          uint64_t hash = 14695981039346656037ULL;
          for (uint8_t b : img->bytes) {
            hash ^= static_cast<uint8_t>(b);
            hash *= 1099511628211ULL;
          }
          runtime->clipboard_.NoteReceivedImageHash(hash);
          hagedesk::WriteLocalClipboardImage(*img);
        }
      }
      return;
    }
  }
  if (json_str.find("\"hage_permissions\"") != std::string::npos) {
    const auto msg = nlohmann::json::parse(json_str, nullptr, false);
    if (msg.is_object() && msg.value("type", std::string()) == "hage_permissions" &&
        source_id == runtime->control_data_label_ &&
        !viewer && runtime->IsAuthorizedController(remote_id)) {
      // Only allow monotonic restriction (e.g., voluntary view-only downgrade);
      // remote controllers can never escalate host-side permissions.
      runtime->permissions_guard_.RestrictMask(remote_id, msg.value("mask", uint32_t{0}));
      return;
    }
  }
  if (json_str.find("\"hage_quick_launch\"") != std::string::npos) {
    const auto msg = nlohmann::json::parse(json_str, nullptr, false);
    if (msg.is_object() && msg.value("type", std::string()) == "hage_quick_launch" &&
        source_id == runtime->control_data_label_ &&
        !viewer && !runtime->unattended_host_ &&
        runtime->IsAuthorizedController(remote_id) &&
        runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermKeyboardMouse)) {
      const std::string command = msg.value("command", std::string());
      if (!command.empty() && command.size() <= 1024) {
#ifdef _WIN32
        const auto starts_with_unc =
            command.rfind("\\\\", 0) == 0 || command.rfind("//", 0) == 0;
        const bool has_ctrl = std::any_of(
            command.begin(), command.end(),
            [](unsigned char c) { return c < 32 || c == 127; });
        if (!starts_with_unc && !has_ctrl) {
          const int wlen = MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, nullptr, 0);
          if (wlen > 1) {
            std::wstring wcmd(static_cast<size_t>(wlen - 1), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, wcmd.data(), wlen);
            // Parse executable + optional arguments cleanly; reject URI schemes
            // (anything containing ':' other than a local drive prefix like C:\).
            std::wstring exe;
            std::wstring args;
            if (!wcmd.empty() && wcmd.front() == L'"') {
              const size_t close_q = wcmd.find(L'"', 1);
              if (close_q != std::wstring::npos) {
                exe = wcmd.substr(1, close_q - 1);
                if (close_q + 1 < wcmd.size()) {
                  args = wcmd.substr(close_q + 1);
                }
              }
            } else {
              const size_t sp = wcmd.find(L' ');
              exe = (sp == std::wstring::npos) ? wcmd : wcmd.substr(0, sp);
              if (sp != std::wstring::npos) args = wcmd.substr(sp + 1);
            }
            const bool unc_exe =
                exe.rfind(L"\\\\", 0) == 0 || exe.rfind(L"//", 0) == 0;
            const size_t colon_pos = exe.find(L':');
            const bool valid_colon =
                colon_pos == std::wstring::npos ||
                (colon_pos == 1 && exe.size() >= 3 &&
                 ((exe[0] >= L'A' && exe[0] <= L'Z') ||
                  (exe[0] >= L'a' && exe[0] <= L'z')) &&
                 (exe[2] == L'\\' || exe[2] == L'/') &&
                 exe.find(L':', 2) == std::wstring::npos);
            if (!exe.empty() && !unc_exe && valid_colon) {
              std::thread([exe, args]() {
                ShellExecuteW(nullptr, L"open", exe.c_str(),
                              args.empty() ? nullptr : args.c_str(), nullptr,
                              SW_SHOWNORMAL);
              }).detach();
            } else {
              LOG_WARN("Blocked unsafe hage_quick_launch target");
            }
          }
        }
#endif
      }
      return;
    }
  }
  const auto preview_json =
      json_str.find("\"deskhub_preview") != std::string::npos
          ? nlohmann::json::parse(json_str, nullptr, false)
          : nlohmann::json{};
  if (preview_json.is_object() &&
      preview_json.value("type", nlohmann::json{}) == "deskhub_preview") {
    if (source_id != runtime->control_data_label_ ||
        !runtime->IsAuthorizedController(remote_id))
      return;
    auto subscription = PreviewSubscription::Parse(preview_json);
    if (!subscription) return;
    if (!runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermAudio)) {
      subscription->audio = false;
    }
    if (runtime->managed_host_frontend_ && !handler->IsDirect()) {
      runtime->preview_subscriptions_.Set(remote_id, *subscription);
      if (subscription->audio) runtime->devices_.StartSpeakerCapturer();
      return;  // The persistent host has already applied/acknowledged this.
    }
    const auto previous = runtime->preview_subscriptions_.Get(remote_id);
    bool accepted = subscription->frame_rate <= 60 || ScreenCapturer::kSupportsHighFrameRate;
    // Apply encoder quality to this controller only; other controllers retain
    // their own demand. MiniRTC owns per-peer video/audio pause state.
    if (accepted && (!previous || subscription->IsNewerThan(*previous))) {
      const bool pause_changed = !previous || (previous->fps == 0) != (subscription->fps == 0);
      if (subscription->fps > 0) {
        const int settings_ret = MiniRtcUpdateVideoSettings(
            bound_peer, wire_id.data(), wire_id.size(),
            static_cast<MiniRtcVideoQuality>(subscription->quality),
            subscription->frame_rate,
            static_cast<MiniRtcVideoDegradationPreference>(
                subscription->EncoderPreference()));
        if (settings_ret != 0) {
          LOG_WARN("deskhub_preview MiniRtcUpdateVideoSettings failed (ret={}); still ensuring video unpaused",
                   settings_ret);
          accepted = false;
        }
      }
      if (accepted && (!previous || previous->max_bitrate_bps.value_or(0) !=
                                       subscription->max_bitrate_bps.value_or(0)))
        accepted = MiniRtcUpdateVideoBitrateLimit(
                       bound_peer, wire_id.data(), wire_id.size(),
                       subscription->max_bitrate_bps.value_or(0)) == 0;
      // Rebalancing bandwidth alone must not force every device to send a
      // keyframe. The pause API requests its own keyframes on resume.
      if (accepted && (!previous || previous->width != subscription->width ||
                       previous->height != subscription->height)) {
        const int res_ret = MiniRtcUpdateVideoResolution(
            bound_peer, wire_id.data(), wire_id.size(),
            subscription->width, subscription->height);
        if (res_ret != 0) {
          LOG_WARN("deskhub_preview MiniRtcUpdateVideoResolution failed (ret={}, {}x{})",
                   res_ret, subscription->width, subscription->height);
          accepted = false;
        }
      }
      // Always unpause video when fps > 0 even if a live settings/resolution
      // update failed transiently, so a controller can never get permanently
      // trapped in video-paused state while mouse/keyboard keep working.
      if (accepted || subscription->fps > 0) {
        const int pause_ret = MiniRtcSetVideoSendPaused(
            bound_peer, wire_id.data(), wire_id.size(),
            subscription->fps == 0);
        if (pause_ret != 0) accepted = false;
        if (pause_changed) {
          LOG_INFO("deskhub_preview video pause state -> paused={} (fps={}, {}x{}, req={}, ret={})",
                   subscription->fps == 0, subscription->fps,
                   subscription->width, subscription->height,
                   subscription->request_id, pause_ret);
        }
      }
      if (accepted)
        accepted =
            MiniRtcSetAudioSendPaused(bound_peer, wire_id.data(), wire_id.size(),
                               !subscription->audio) == 0;
      if (accepted && subscription->audio)
        runtime->devices_.StartSpeakerCapturer();
    }
    if (accepted) runtime->preview_subscriptions_.Set(remote_id, *subscription);
    const auto reply = nlohmann::json{
        {"type", "deskhub_preview_status"},
        {"version", subscription->version},
        {"request_id", subscription->request_id},
        {"accepted",
         accepted}}.dump();
    PeerSendReliableDataFrameToPeer(bound_peer, reply.data(), reply.size(),
                                runtime->control_data_label_.c_str(),
                                wire_id.data(), wire_id.size());
    return;
  }
  if (preview_json.is_object() &&
      preview_json.value("type", nlohmann::json{}) ==
          "deskhub_preview_status") {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props && source_id == props->control_data_label_) {
      try {
        if ((preview_json.at("version") == 1 ||
             preview_json.at("version") == 2) &&
            preview_json.at("request_id").is_number_unsigned() &&
            preview_json.at("request_id").get<uint64_t>() > 0 &&
            preview_json.at("request_id").get<uint64_t>() <= UINT32_MAX &&
            preview_json.at("accepted").is_boolean()) {
          std::lock_guard lock(props->video_settings_mutex_);
          if (props->preview_subscription_supported_)
            props->confirmed_frame_rate_.PreviewReply(
                preview_json.at("request_id").get<uint32_t>(),
                preview_json.at("accepted").get<bool>());
        }
      } catch (...) {
      }
    }
    return;
  }
  RemoteAction remote_action{};
  if (!remote_action.from_json(json_str)) {
    if (remote_action.type == ControlType::cursor_image)
      LOG_WARN("Invalid cursor image packet");
    else
      LOG_ERROR("Failed to parse RemoteAction JSON payload");
    return;
  }

  if (remote_action.type == ControlType::display_windows) {
    if (viewer || source_id != runtime->control_data_label_ ||
        !runtime->IsAuthorizedController(remote_id) ||
        !runtime->devices_.SupportsDisplayWindows()) return;
    std::unique_lock lock(runtime->connection_status_mutex_);
    if (!runtime->controller_connection_epochs_.contains(remote_id)) return;
    if (remote_action.window_displays.empty())
      runtime->controller_display_windows_.erase(remote_id);
    else
      runtime->controller_display_windows_[remote_id] = std::move(remote_action.window_displays);
    return;
  }
  if (remote_action.type == ControlType::microphone_request) {
    if (!viewer && source_id == runtime->control_data_label_)
      runtime->HandleMicrophoneRequest(remote_id, handler, remote_action.microphone);
    return;
  }
  if (remote_action.type == ControlType::microphone_status) {
    if (viewer && source_id == viewer->control_data_label_) {
      std::lock_guard lock(viewer->microphone_reply_mutex_);
      if (viewer->microphone_request_id_ == remote_action.microphone.request_id)
        viewer->microphone_reply_ = remote_action.microphone.state;
    }
    return;
  }

  if (remote_action.type == ControlType::display_resolution_status) {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props && source_id == props->control_data_label_ && !props->closing_ &&
        props->connection_status_ == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
      std::lock_guard lock(props->display_resolution_mutex_);
      const auto confirmed = props->display_resolution_.Complete(
          remote_action.resolution_change, std::move(remote_action.display_resolutions));
      if (confirmed && !runtime->remote_resolutions_.Remember(props->device_preference_key_, *confirmed))
        LOG_WARN("Could not save remote display resolution");
    }
    return;
  }
  if (remote_action.type == ControlType::display_resolution) {
    if (!viewer &&
        (source_id == runtime->control_data_label_ || source_id == kWebControlStream) &&
        runtime->IsAuthorizedController(remote_id) &&
        runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermKeyboardMouse))
      runtime->QueueDisplayResolutionChange(remote_id, handler, remote_action.resolution_change);
    return;
  }
  if (remote_action.type == ControlType::video_codec_status) {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props && source_id == props->control_data_label_ &&
        !props->closing_ &&
        props->connection_status_ == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
      props->net_traffic_stats_.StoreRemoteVideoEncoder(remote_action.vcs.encoder,
                                                      remote_action.vcs.hevc_timeout_stream);
    }
    return;
  }

  if (remote_action.type == ControlType::video_settings_status) {
    if (auto props = runtime->FindRemoteSession(remote_id)) {
      if (source_id != props->control_data_label_) return;
      std::lock_guard lock(props->video_settings_mutex_);
      if (!props->video_settings_supported_ ||
          (remote_action.vs.frame_rate > 60 && !props->high_frame_rate_supported_)) return;
      if (remote_action.vs.accepted &&
          (!props->applied_video_settings_.accepted ||
           static_cast<int32_t>(remote_action.vs.request_id -
                                props->applied_video_settings_.request_id) > 0)) {
        props->applied_video_settings_ = remote_action.vs;
        props->confirmed_frame_rate_.SetEncoderRate(remote_action.vs.frame_rate);
      }
      if (remote_action.vs.request_id != props->video_settings_.request_id) return;
      props->video_settings_pending_ = false;
      props->video_settings_failed_ = !remote_action.vs.accepted;
      props->video_settings_fallback_reason_ = remote_action.vs.fallback_reason;
      if (remote_action.vs.change_cause != 0) {
        props->video_settings_change_cause_ = remote_action.vs.change_cause;
      }
      props->video_settings_first_frame_confirmed_ = false;
      if (remote_action.vs.accepted) {
        props->video_settings_ = remote_action.vs;
        props->applied_video_settings_ = remote_action.vs;
        if (remote_action.vs.fallback_reason == 0) {
          props->video_settings_fallback_reason_ = 0;
        }
      } else {
        const auto request_id = props->video_settings_.request_id;
        props->video_settings_ = props->applied_video_settings_;
        props->video_settings_.request_id = request_id;
      }
    }
    return;
  }
  if (remote_action.type == ControlType::video_settings) {
    // Web multiplexes its reliable control actions on a single DataChannel.
    // Accept that transport's source alias while retaining controller admission.
    if ((source_id != runtime->control_data_label_ &&
         source_id != kWebControlStream) ||
        !runtime->IsAuthorizedController(remote_id))
      return;
    const auto& settings = remote_action.vs;
    int fallback_reason = static_cast<int>(VideoSettingsFallbackReason::kNone);
    bool base_accepted = false;
    if (settings.frame_rate > 60 && !ScreenCapturer::kSupportsHighFrameRate) {
      fallback_reason =
          static_cast<int>(VideoSettingsFallbackReason::kHighFrameRateUnsupported);
    } else if (MiniRtcUpdateVideoSettings(
                   bound_peer, wire_id.data(), wire_id.size(),
                   static_cast<MiniRtcVideoQuality>(settings.quality),
                   settings.frame_rate,
                   static_cast<MiniRtcVideoDegradationPreference>(
                       settings.preference)) == 0) {
      base_accepted = true;
    } else {
      fallback_reason =
          static_cast<int>(VideoSettingsFallbackReason::kEncoderReconfigFailed);
    }
    bool actual_color_444 = false;
    bool color_444_ok = true;
    if (base_accepted) {
      runtime->preview_subscriptions_.SetVideoFrameRate(remote_id, settings.frame_rate);
      bool prev_color_444 = false;
      {
        std::unique_lock lock(runtime->connection_status_mutex_);
        prev_color_444 = runtime->color_444_controllers_.count(remote_id) > 0;
        if (settings.color_444) {
          runtime->color_444_controllers_.insert(remote_id);
        } else {
          runtime->color_444_controllers_.erase(remote_id);
        }
        runtime->devices_.SetPreferBgraNative(
            !runtime->color_444_controllers_.empty());
      }
      if (settings.color_444 || prev_color_444) {
        if (MiniRtcSetVideoColor444(bound_peer, wire_id.data(), wire_id.size(),
                                    settings.color_444) == 0) {
          actual_color_444 = settings.color_444;
        } else if (settings.color_444) {
          color_444_ok = false;
          actual_color_444 = false;
          fallback_reason = static_cast<int>(
              MiniRtcSupportsHevc444Encode()
                  ? VideoSettingsFallbackReason::kCodecNotHevc
                  : VideoSettingsFallbackReason::kColor444Unsupported);
          std::unique_lock lock(runtime->connection_status_mutex_);
          runtime->color_444_controllers_.erase(remote_id);
          runtime->devices_.SetPreferBgraNative(
              !runtime->color_444_controllers_.empty());
        }
      }
    }
    remote_action.vs.color_444 = actual_color_444;
    remote_action.vs.accepted = base_accepted && color_444_ok;
    remote_action.vs.fallback_reason = fallback_reason;
    LOG_INFO(
        "Video settings: source={} request={} quality={} fps={} preference={} "
        "color_444={} accepted={} cause={} fallback_reason={}",
        source_id, settings.request_id, settings.quality, settings.frame_rate,
        settings.preference, remote_action.vs.color_444, remote_action.vs.accepted,
        remote_action.vs.change_cause, remote_action.vs.fallback_reason);
    remote_action.type = ControlType::video_settings_status;
    const auto message = remote_action.to_json();
    PeerSendReliableDataFrameToPeer(bound_peer, message.data(), message.size(),
                                runtime->control_data_label_.c_str(),
                                wire_id.data(), wire_id.size());
    return;
  }
  if (remote_action.type == ControlType::privacy_status) {
    if (auto props = runtime->FindRemoteSession(remote_id)) {
      if (source_id != props->control_data_label_) return;
      std::lock_guard lock(props->privacy_status_mutex_);
      if (!props->privacy_status_received_ ||
          static_cast<int32_t>(remote_action.ps.revision - props->privacy_status_.revision) >= 0) {
        if (props->privacy_status_received_ &&
            static_cast<int32_t>(remote_action.ps.local_unlock_revision -
                                 props->privacy_status_.local_unlock_revision) > 0)
          props->privacy_unlock_notice_ = true;
        if (remote_action.ps.state == PrivacyState::on)
          props->privacy_unlock_notice_ = false;
        props->privacy_status_ = remote_action.ps;
        props->privacy_status_received_ = true;
        props->privacy_status_tick_ = SDL_GetTicks();
        if (static_cast<int32_t>(remote_action.ps.revision - props->privacy_request_revision_) > 0 &&
            remote_action.ps.state != PrivacyState::starting &&
            remote_action.ps.state != PrivacyState::stopping)
          props->privacy_command_pending_ = false;
      }
    }
    return;
  }
  if (remote_action.type == ControlType::privacy_command) {
    if (runtime->unattended_host_ || viewer) return;
    if (source_id == runtime->control_data_label_ &&
        runtime->IsAuthorizedController(remote_id) &&
        runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermPrivacyScreen))
      runtime->QueuePrivacyCommand(remote_id, remote_action.pc);
    return;
  }
  if (RemoteInputDispatcher::Accepts(remote_action)) {
    if (!runtime->IsAuthorizedController(remote_id)) return;
    if (remote_action.type == ControlType::touch_frame && source_id != runtime->mouse_label_) return;
    if (remote_action.type == ControlType::text_input &&
        source_id != runtime->keyboard_label_) return;
    if (runtime->remote_input_.Push(remote_id, remote_action) ==
        RemoteInputDispatcher::Result::overflow)
      LOG_WARN(
          "Remote input queue overflow: clearing stale input and releasing "
          "keys/buttons");
    return;
  }
  if (remote_action.type == ControlType::audio_capture) {
    if (!runtime->IsAuthorizedController(remote_id)) return;
    if (!runtime->permissions_guard_.Allows(remote_id, hagedesk::kPermAudio)) {
      remote_action.a = false;
    }
#ifdef _WIN32
    if (runtime->privacy_.Engaged() && !IsWindowsPrivacyDesktopAvailable())
      runtime->privacy_.SuspendForDesktop();
#endif
  }
  if (remote_action.type == ControlType::service_status) {
    if (auto props = runtime->FindRemoteSession(remote_id)) {
      runtime->ApplyRemoteServiceStatus(*props, remote_action.ss);
    }
    return;
  }

  if (remote_action.type == ControlType::cursor_image) {
    if (!viewer || (source_id != viewer->mouse_label_ &&
                    source_id != kCursorImageStream)) return;
    std::function<void()> refresh;
    {
      std::lock_guard lock(viewer->remote_cursor_state_mutex_);
      const auto id = remote_action.cursor_bitmap.image_id;
      // Repeated references do not change admission order. The sender has no
      // image-cache acknowledgement, so keeping both caches FIFO prevents
      // their eviction order from diverging.
      if (viewer->cursor_images_.Find(id)) return;
      auto bitmap = DecodeCursorImage(remote_action.cursor_bitmap);
      if (!bitmap) LOG_WARN("Failed to decode cursor image: id={}", id);
      if (bitmap && viewer->remote_cursor_state_.image_id == id)
        refresh = viewer->refresh_cursor_image_;
      // Keep failed entries in wire LRU order. A later state referencing one
      // can still display the semantic cursor.
      viewer->cursor_images_.Insert(id, std::move(bitmap));
    }
    if (refresh) refresh();
    return;
  }

  if (remote_action.type == ControlType::cursor_state) {
    const auto& props = viewer;
    if (!props || source_id != props->mouse_label_) return;

    std::lock_guard lock(props->remote_cursor_state_mutex_);
    const uint32_t previous_seq = props->remote_cursor_state_.seq;
    const bool is_newer =
        !props->remote_cursor_state_received_ ||
        static_cast<int32_t>(remote_action.cs.seq - previous_seq) > 0;
    if (is_newer) {
      const bool changed =
          !props->remote_cursor_state_received_ ||
          props->remote_cursor_state_.visible != remote_action.cs.visible ||
          props->remote_cursor_state_.shape != remote_action.cs.shape ||
          props->remote_cursor_state_.render_mode !=
              remote_action.cs.render_mode ||
          props->remote_cursor_state_.hidden_reason !=
              remote_action.cs.hidden_reason;
      CursorState merged = remote_action.cs;
      if (!remote_action.cs.position_update &&
          props->remote_cursor_state_received_) {
        merged.position_valid = props->remote_cursor_state_.position_valid;
        merged.x = props->remote_cursor_state_.x;
        merged.y = props->remote_cursor_state_.y;
        merged.display_id = props->remote_cursor_state_.display_id;
      }
      props->remote_cursor_state_ = merged;
      props->remote_cursor_state_received_ = true;
      props->cursor_presentation_.Observe(merged, SDL_GetTicks());
      if (changed) {
        LOG_DEBUG("Received cursor state: seq={}, visible={}, shape={}, "
                 "mode={}, reason={}",
                 remote_action.cs.seq, remote_action.cs.visible,
                 static_cast<int>(remote_action.cs.shape),
                 static_cast<int>(remote_action.cs.render_mode),
                 static_cast<int>(remote_action.cs.hidden_reason));
      }
    }
    return;
  }

  if (remote_action.type == ControlType::display_switch_ack) {
    auto props = runtime->FindRemoteSession(remote_id);
    if (props && remote_action.d >= 0) {
      props->selected_display_.store(remote_action.d);
      {
        std::lock_guard lock(props->video_settings_mutex_);
        props->video_settings_change_cause_ =
            static_cast<int>(VideoSettingsChangeCause::kDisplaySwitch);
        props->video_settings_first_frame_confirmed_ = false;
        props->baseline_display_width_ = 0;
        props->baseline_display_height_ = 0;
      }
      LOG_DEBUG("Host confirmed display switch to {} for {}",
                remote_action.d + 1, remote_id);
    }
    return;
  }

  if (remote_action.type == ControlType::host_infomation) {
    if (source_id == runtime->control_data_label_ || source_id == kWebControlStream) {
      handler->ClipboardText().SetSupport(remote_id, remote_action.i.supports_chunked_clipboard_text);
      runtime->transfers_.SetBrowserSupport(handler, remote_id,
          remote_action.i.supports_file_browser, remote_action.i.platform);
      runtime->clipboard_.SetFileSupport(remote_id, handler,
          remote_action.i.supports_file_clipboard && remote_action.i.file_clipboard_version == 2);
    }
    bool is_client_mode = false;
    std::shared_ptr<GuiRuntime::RemoteSession> props;
    {
      std::shared_lock lock(runtime->remote_sessions_mutex_);
      auto props_it = runtime->remote_sessions_.find(remote_id);
      if (props_it != runtime->remote_sessions_.end()) {
        is_client_mode = true;
        props = props_it->second;
      }
    }

    if (is_client_mode) {
      if (props && source_id == props->control_data_label_) {
        std::lock_guard lock(props->display_resolution_mutex_);
        props->display_resolution_.displays = std::move(remote_action.display_resolutions);
      }
      if (props && source_id == props->control_data_label_) {
        std::lock_guard lock(props->remote_version_mutex_);
        props->remote_host_info_received_ = true;
        props->wayland_share_ended_ = remote_action.i.wayland_share_ended;
        props->display_windows_supported_ = remote_action.i.supports_display_windows;
        props->display_windows_reported_ = remote_action.i.display_windows_reported;
        props->relative_mouse_supported_ = remote_action.i.supports_relative_mouse;
        props->precise_wheel_supported_ = remote_action.i.supports_precise_wheel;
        props->microphone_supported_ = remote_action.i.supports_microphone;
        props->remote_platform_ = remote_action.i.platform;
        props->recent_platform_ = remote_action.i.platform;
        props->remote_app_version_ = IsValidAppVersion(remote_action.i.app_version)
                                        ? remote_action.i.app_version : "";
      }
      // Negotiate live settings only on the reliable control stream. Old
      // hosts omit this capability and retain their existing video behavior.
      if (props && source_id == props->control_data_label_) {
        std::lock_guard lock(props->video_settings_mutex_);
        const bool first_advertisement = !props->video_settings_supported_;
        props->preview_subscription_supported_ =
            remote_action.i.supports_deskhub_preview;
        props->preview_resolution_supported_ =
            remote_action.i.supports_deskhub_resolution;
        props->high_frame_rate_supported_ = remote_action.i.supports_high_frame_rate;
        if (!props->high_frame_rate_supported_) {
          props->video_settings_.frame_rate = std::min(60, props->video_settings_.frame_rate);
          props->applied_video_settings_.frame_rate = std::min(60, props->applied_video_settings_.frame_rate);
        }
        props->preview_fps15_supported_ = remote_action.i.supports_deskhub_fps15;
        props->preview_bandwidth_supported_ = remote_action.i.supports_deskhub_bandwidth;
        props->video_settings_supported_ =
            remote_action.i.supports_video_settings;
        const bool hevc_preferred =
            runtime->config_center_->GetVideoEncodeFormat() ==
            ConfigCenter::VIDEO_ENCODE_FORMAT::H265;
        props->color_444_supported_ =
            remote_action.i.supports_color_444 &&
            MiniRtcSupportsHevc444Decode() && hevc_preferred;
        if (!props->color_444_supported_) {
          props->video_settings_.color_444 = false;
          props->applied_video_settings_.color_444 = false;
        }
        if (first_advertisement && props->video_settings_supported_) {
          RemoteAction settings{};
          settings.type = ControlType::video_settings;
          ++props->video_settings_.request_id;
          props->video_settings_pending_ = true;
          props->video_settings_request_tick_ = SDL_GetTicks();
          settings.vs = props->video_settings_;
          const auto message = settings.to_json();
          MiniRtcSendReliableDataFrame(
              handler->IsDirect() ? handler->DirectPeer() : props->peer_,
              message.data(), message.size(),
              props->control_data_label_.c_str());
        }
      }
      // client mode
      if (props) {
        std::lock_guard lock(props->remote_version_mutex_);
        if (props->remote_host_name_.empty()) {
          props->remote_host_name_ = std::string(remote_action.i.host_name,
                                                 remote_action.i.host_name_size);
          LOG_DEBUG("Remote hostname: [{}]", props->remote_host_name_);
        }
        // Preserve legacy hosts' initial display list on their original data
        // channel; live topology updates use the reliable control channel.
        if (source_id == props->control_data_label_ ||
            (source_id == props->data_label_ && !props->remote_host_info_received_ &&
             props->display_info_list_.empty())) {
          props->display_info_list_.clear();
          for (int i = 0; i < remote_action.i.display_num; i++) {
            auto display = DisplayInfo(
                remote_action.i.display_list[i], remote_action.i.left[i],
                remote_action.i.top[i], remote_action.i.right[i],
                remote_action.i.bottom[i]);
            if (remote_action.i.display_models && remote_action.i.display_models[i])
              display.model = remote_action.i.display_models[i];
            props->display_info_list_.push_back(std::move(display));
          }
        }
        props->recent_connection_dirty_ = true;
      }
      FreeRemoteAction(remote_action);
    } else {
      // server mode
      std::string host_name(remote_action.i.host_name,
                            remote_action.i.host_name_size);
      {
        std::unique_lock lock(runtime->connection_status_mutex_);
        runtime->connection_host_names_[remote_id] = host_name;
        if (handler->incoming_history_) {
          auto& history = runtime->controller_history_[remote_id];
          auto& record = history.record;
          if (record.remote_host_name != host_name || record.platform != remote_action.i.platform) {
            record.remote_host_name = host_name;
            record.platform = remote_action.i.platform;
            if (history.store) runtime->QueueIncomingHistory(history);
          }
        }
        runtime->incoming_controllers_changed_ = true;
        if (source_id == runtime->control_data_label_) {
          if (remote_action.i.supports_cursor_image)
            runtime->cursor_image_controllers_.insert(remote_id);
          else
            runtime->cursor_image_controllers_.erase(remote_id);
          if (remote_action.i.supports_video_codec_status)
            runtime->codec_status_controllers_.insert(remote_id);
          else
            runtime->codec_status_controllers_.erase(remote_id);
        }
      }
      LOG_DEBUG("Remote hostname: [{}]", host_name);
      if (source_id == runtime->control_data_label_) {
        runtime->ReceiveDisplayResolutionStartup(remote_id, handler,
            std::move(remote_action.preferred_display_resolutions));
        runtime->SetControllerPrivacySupport(
            remote_id, remote_action.i.supports_privacy_screen);
      }
      FreeRemoteAction(remote_action);
    }
  } else {
    if (remote_action.type == ControlType::audio_capture) {
      runtime->preview_subscriptions_.SetLegacyAudio(remote_id, remote_action.a);
      if (runtime->managed_host_frontend_ && !handler->IsDirect()) {
        if (remote_action.a) runtime->devices_.StartSpeakerCapturer();
        return;
      }
      // A negotiated subscription remains authoritative if a legacy capture
      // command arrives after it (e.g. when unmuting an inactive window).
      const auto subscription = runtime->preview_subscriptions_.Get(remote_id);
      const bool paused = subscription ? !subscription->audio : !remote_action.a;
      const int ret = MiniRtcSetAudioSendPaused(bound_peer, wire_id.data(),
                                         wire_id.size(), paused);
      if (remote_action.a)
        runtime->devices_.StartSpeakerCapturer();
      else if (ret != 0 && !runtime->preview_subscriptions_.WantsAudio(runtime->ConnectedControllers()))
        // On legacy transports stop shared capture only after the last listener.
        runtime->devices_.StopSpeakerCapturer();
    }
  }
}

InputOutcome GuiRuntime::ApplyRemoteInput(const std::string& remote_id,
                                  const RemoteAction& remote_action) {
  if (!IsAuthorizedController(remote_id)) return InputOutcome::ignored;
  if (remote_action.type != ControlType::display_id &&
      !permissions_guard_.Allows(remote_id, hagedesk::kPermKeyboardMouse)) {
    return InputOutcome::ignored;
  }
  if (remote_action.type == ControlType::mouse && remote_action.m.relative &&
      !HostSupportsRelativeMouse())
    return InputOutcome::ignored;
  if (remote_action.type == ControlType::text_input) {
    return keyboard_.ApplyRemoteText(remote_id, remote_action.text);
  }
#ifdef _WIN32
  const bool keyboard_input = remote_action.type == ControlType::keyboard ||
                              remote_action.type == ControlType::keyboard_state;
  if (!keyboard_input && privacy_.Engaged() &&
      !IsWindowsPrivacyDesktopAvailable())
    privacy_.SuspendForDesktop();
#endif
  if (remote_action.type == ControlType::service_command) {
    if (privacy_.Engaged()) {
      privacy_.Fail(
          "Security shortcut requested; privacy screen will turn off");
    }
#if _WIN32
    if (remote_action.c.flag == ServiceCommandFlag::send_sas) {
      pending_windows_service_sas_.store(true, std::memory_order_relaxed);
      return InputOutcome::applied;
    } else if (remote_action.c.flag == ServiceCommandFlag::lock_workstation) {
      if (!LockWorkStation()) {
        LOG_WARN("Remote lock workstation request failed, error={}",
                 GetLastError());
        return InputOutcome::failed;
      }
      return InputOutcome::applied;
    }
#elif defined(__OHOS__)
    if (!SendHarmonySystemShortcut(remote_action.c.flag)) {
      LOG_WARN(
          "Harmony system shortcut unsupported or unauthorized, command={}",
          static_cast<int>(remote_action.c.flag));
      return InputOutcome::failed;
    }
    return InputOutcome::applied;
#endif
    return InputOutcome::ignored;
  }

  const int display = selected_display_.load();
  if (remote_action.type == ControlType::touch_frame)
    return devices_.ApplyTouch(remote_id, remote_action, display);
  if (is_server_mode_ && remote_action.type == ControlType::mouse) {
    std::lock_guard lock(remote_pointer_input_mutex_);
    const auto now = std::chrono::steady_clock::now();
    auto [position, first] = last_remote_pointer_input_time_.try_emplace(remote_id, now);
    // Relative input has no predicted screen position. Its sender needs the
    // host's actual hotspot to point at menus while its own mouse is captured.
    position->second = remote_action.m.relative ? std::chrono::steady_clock::time_point{} : now;
    if (first) LOG_INFO("Remote pointer input received");
  }

  if (remote_action.type == ControlType::mouse) {
    return devices_.ApplyRemoteMouse(remote_id, remote_action.m.flag,
        [this, &remote_id, &remote_action, display] {
          return InjectRemoteMouse(remote_id, remote_action.m, display);
        });
  } else if (remote_action.type == ControlType::keyboard) {
    return keyboard_.ApplyRemoteEvent(remote_id, remote_action);
  } else if (remote_action.type == ControlType::keyboard_state) {
    return keyboard_.ApplyRemoteState(remote_id, remote_action);
  } else if (remote_action.type == ControlType::display_id) {
    const int ret = devices_.SwitchDisplay(remote_action.d);
    if (ret == 0) {
      selected_display_ = remote_action.d;
      devices_.RequestVideoRefresh();
      const std::string stream_id = MakeDisplayStreamId(remote_action.d);
      WithController(remote_id, [&](MiniRtcPeerPtr* peer, const std::string&) {
        return MiniRtcRequestVideoKeyFrame(peer, stream_id.c_str());
      });
      RemoteAction ack{};
      ack.type = ControlType::display_switch_ack;
      ack.d = remote_action.d;
      const auto ack_msg = ack.to_json();
      SendControllerData(remote_id, ack_msg.data(), ack_msg.size(),
                         control_data_label_.c_str());
      return InputOutcome::applied;
    } else {
      LOG_WARN("Display switch skipped, invalid display_id={}",
               remote_action.d);
      return InputOutcome::failed;
    }
  }
  return InputOutcome::ignored;
}

InputOutcome GuiRuntime::InjectRemoteMouse(const std::string& remote_id,
                                          const Mouse& incoming, int display) {
  RemoteAction remote_action{};
  remote_action.type = ControlType::mouse;
  remote_action.m = incoming;
#if _WIN32
  auto& mouse = remote_action.m;
  POINT anchor{};
  const HWND locked = mouse.relative ? nullptr : GetLockedMouseWindow(anchor);
  bool translated = false;
  if (locked) {
    const auto displays = devices_.display_info_list();
    if (display < 0 || display >= static_cast<int>(displays.size())) return InputOutcome::failed;
    const auto& target = displays[display];
    if (anchor.x >= target.left && anchor.x < target.right &&
        anchor.y >= target.top && anchor.y < target.bottom) {
      if (!std::isfinite(mouse.x) || !std::isfinite(mouse.y)) return InputOutcome::failed;
      mouse = locked_mouse_motion_[remote_id].Translate(incoming, locked, target);
      translated = true;
    }
  }
  if (!translated) locked_mouse_motion_.erase(remote_id);
  if (is_server_mode_) {
    static const bool process_elevated = IsAdministratorProcess();
    std::string response;
    bool attempted_user_input = false;
    const bool delivered = DispatchDesktopInput(
        [&] {
          return PreferUserDesktopInput(
              IsCurrentSessionUserDesktopActive(), windows_consent_ui_.load(),
              local_service_available_.load(), process_elevated);
        },
        [&] {
          attempted_user_input = true;
          SetLastError(ERROR_SUCCESS);
          const bool sent = devices_.SendMouseCommand(remote_action, display);
          const DWORD error = GetLastError();
          const bool blocked =
              error == ERROR_ACCESS_DENIED || error == ERROR_GEN_FAILURE;
          return DesktopInputResult{
              sent, IsDesktopTransitionInputError(error) || blocked, blocked};
        },
        [&]() -> DesktopInputResult {
          int x = 0, y = 0;
          if (mouse.relative) {
            if (mouse.flag == MouseFlag::move) {
              if (!std::isfinite(mouse.dx) || !std::isfinite(mouse.dy)) return {};
              x = std::lround(std::clamp(mouse.dx, -kMaxRelativeMouseDelta,
                                         kMaxRelativeMouseDelta));
              y = std::lround(std::clamp(mouse.dy, -kMaxRelativeMouseDelta,
                                         kMaxRelativeMouseDelta));
            }
          } else if (!BuildAbsoluteMousePosition(devices_.display_info_list(), display,
                                                 mouse.x, mouse.y, &x, &y)) {
            LOG_WARN(
                "Secure desktop mouse injection skipped, invalid display "
                "mapping: display_index={}, x={}, y={}",
                display, remote_action.m.x, remote_action.m.y);
            return {};
          }

          int flag = static_cast<int>(mouse.flag);
          int wheel = mouse.s;
          if (mouse.wheel_delta != 0) {
            flag = mouse.flag == MouseFlag::wheel_vertical
                       ? kServicePreciseWheelVertical : kServicePreciseWheelHorizontal;
            wheel = mouse.wheel_delta;
          }
          response = devices_.SendServiceMouseCommand(x, y, wheel, flag, mouse.relative);
          auto json = nlohmann::json::parse(response, nullptr, false);
          const bool sent = json.is_object() && json.value("ok", false);
          static thread_local bool logged_service_input = false;
          if (sent && !logged_service_input) {
            logged_service_input = true;
            LOG_INFO("Secure desktop pointer injection succeeded: stage='{}', desktop='{}'",
                     WindowsInputStage(), json.value("desktop", ""));
          }
          const std::string error =
              json.is_object() ? json.value("error", "") : "";
          // An older service explicitly rejected the new command before injection.
          if (mouse.relative && !attempted_user_input && error == "unknown_command" &&
              PreferUserDesktopInput(IsCurrentSessionUserDesktopActive(),
                                     windows_consent_ui_.load()))
            return {devices_.SendMouseCommand(remote_action, display)};
          return {sent, IsDesktopInputSetupPending(error)};
        });
    if (!delivered && !response.empty()) {
      LogSecureDesktopInputBlocked(&last_local_secure_input_block_log_tick_,
                                   "local", WindowsInputStage().c_str());
      LOG_WARN(
          "Secure desktop mouse injection failed, x={}, y={}, wheel={}, "
          "flag={}, response={}",
          remote_action.m.x, remote_action.m.y, remote_action.m.s,
          static_cast<int>(remote_action.m.flag), response);
    }
    return delivered ? InputOutcome::applied : InputOutcome::failed;
  }
#endif
  uint64_t modifier_flags = 0;
#ifdef __APPLE__
  modifier_flags = keyboard_.RemotePointerModifierFlags(remote_id);
#endif
  return devices_.SendMouseCommand(remote_action, display, modifier_flags)
      ? InputOutcome::applied : InputOutcome::failed;
}

}  // namespace crossdesk
