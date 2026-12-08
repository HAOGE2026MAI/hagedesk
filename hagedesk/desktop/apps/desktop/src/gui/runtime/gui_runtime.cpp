#include "runtime/gui_runtime.h"

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <web_clipboard_protocol.h>
#include "localization.h"
#include "rd_log.h"
#include "version_checker/version_checker.h"
#ifdef _WIN32
#include "platform/windows/executable_path.h"
#include "platform/windows/input/windows_input_injector.h"
#include "platform/windows/service/autostart_control.h"
#include "service_host.h"
#include "unattended_config.h"
#endif
#if defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/headless/headless_console.h"
#endif

namespace crossdesk {

GuiRuntime::GuiRuntime()
    : clipboard_(*this), devices_(*this), transfers_(*this), settings_(*this),
      keyboard_(*this),
      remote_input_(
          [this](const std::string& id, const RemoteAction& action) {
#ifdef _WIN32
            ScopedUserDesktopInputThread input_thread;
#endif
            return ApplyRemoteInput(id, action);
          },
          [this](const std::string& id) {
#ifdef _WIN32
            ScopedUserDesktopInputThread input_thread;
            locked_mouse_motion_.erase(id);
#endif
            const bool keys_released =
                keyboard_.ReleaseRemotePressedKeys(id, "input_queue_reset");
            const bool touch_released = devices_.ReleaseTouch(id);
            const bool mouse_released = devices_.ReleaseRemoteMouseButtons(id);
            std::lock_guard lock(remote_pointer_input_mutex_);
            last_remote_pointer_input_time_.erase(id);
            return keys_released && mouse_released && touch_released ? InputOutcome::applied
                                                   : InputOutcome::failed;
          },
          [](const std::string& id, int64_t queued_ms, int64_t execution_ms,
             InputOutcome outcome) {
            LOG_DEBUG("Remote input result for peer={}", id);
            LOG_WARN(
                "Remote input result: queue_ms={} execution_ms={} result={}",
                queued_ms, execution_ms, InputOutcomeName(outcome));
          },
          [this] { return devices_.ResetToInitialDisplay(); },
          [this](const std::string& id, unsigned mask) {
#ifdef _WIN32
            ScopedUserDesktopInputThread input_thread;
#endif
            return devices_.ReleaseRemoteMouseButtons(id, mask)
                       ? InputOutcome::applied : InputOutcome::failed;
          }) {}

GuiRuntime::~GuiRuntime() {
  StopHageDeskAsyncWork();
  {
    std::lock_guard lock(automation_mutex_);
    automation_closing_ = true;
    automation_tasks_.clear();
  }
  remote_input_.Stop();
#if _WIN32
  windows_rdp_handoff_allowed_->store(false, std::memory_order_relaxed);
  windows_rdp_handoff_connected_->store(false, std::memory_order_relaxed);
  if (windows_service_worker_) windows_service_worker_->Reset();
#endif
  clipboard_.Shutdown();
  terminal_service_.SetSendCallback({});
  port_forward_mux_.SetSendCallback({});
  terminal_service_.ShutdownAll();
  port_forward_mux_.ShutdownAll();
  lan_.reset();
  transfers_.Shutdown();
  WaitForSessionCleanup();
  RestoreHostDisplayResolutions(true);
}

void GuiRuntime::StopHageDeskAsyncWork() {
  if (!hage_async_state_) return;
  hage_async_state_->shutting_down.store(true, std::memory_order_release);
  std::lock_guard<std::mutex> lock(hage_async_state_->ui_tasks_mutex);
  hage_async_state_->ui_tasks.clear();
}

void GuiRuntime::InitializeHageDeskSubsystems() {
  if (local_machine_id_.empty()) {
    local_machine_id_ = hagedesk::GetMachineId();
  }
  // 1. Check zero-config server bootstrap (adjacent hagedesk.server.json or
  //    HageDesk-srv=<token>.exe filename) before creating HubClient / signaling.
#ifdef _WIN32
  wchar_t exe_buf[MAX_PATH] = {};
  if (GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0 && config_center_) {
    const std::filesystem::path exe_path(exe_buf);
    if (auto prof = hagedesk::DetectBootstrapProfile(exe_path)) {
      hagedesk::ApplyServerProfile(*config_center_, *prof);
    }
    // Launch out-of-process GPU prober asynchronously if present beside exe.
    const auto probe_exe = exe_path.parent_path() / L"HageDeskProbe.exe";
    std::error_code ec;
    if (std::filesystem::is_regular_file(probe_exe, ec) && path_manager_) {
      const auto out_file = path_manager_->GetCachePath() / "codec_profile.json";
      std::wstring cmd = L"\"" + probe_exe.wstring() + L"\" --out \"" +
                         out_file.wstring() + L"\"";
      auto async_state = hage_async_state_;
      std::thread([cmd, out_file, async_state]() {
        if (!async_state ||
            async_state->shutting_down.load(std::memory_order_acquire)) {
          return;
        }
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::wstring mutable_cmd = cmd;
        if (CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
          constexpr DWORD kMaxWaitMs = 8000;
          constexpr DWORD kPollSliceMs = 100;
          DWORD waited = 0;
          DWORD wait_res = WAIT_TIMEOUT;
          while (waited < kMaxWaitMs) {
            if (async_state->shutting_down.load(std::memory_order_acquire)) {
              break;
            }
            wait_res = WaitForSingleObject(pi.hProcess, kPollSliceMs);
            if (wait_res != WAIT_TIMEOUT) break;
            waited += kPollSliceMs;
          }
          if (wait_res == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 500);
          }
          CloseHandle(pi.hThread);
          CloseHandle(pi.hProcess);
          if (wait_res != WAIT_OBJECT_0 ||
              async_state->shutting_down.load(std::memory_order_acquire)) {
            return;
          }
          std::ifstream ifs(out_file);
          if (ifs) {
            std::stringstream ss;
            ss << ifs.rdbuf();
            auto j = nlohmann::json::parse(ss.str(), nullptr, false);
            if (j.is_object() && j.contains("primary_gpu") &&
                j["primary_gpu"].is_string()) {
              std::lock_guard<std::mutex> lock(async_state->gpu_mutex);
              async_state->probe_primary_gpu = j["primary_gpu"].get<std::string>();
            }
          }
        }
      }).detach();
    }
  }
#endif

  // 2. Initialize HubClient config snapshot with configured endpoint + pinned trust.
  if (config_center_ && hage_async_state_) {
    std::string pin = config_center_->GetTlsSpkiPinSha256();
    const std::string ca_pem = config_center_->GetTlsCustomCaPem();
    const std::string hub_url = config_center_->GetHubServerUrl();
    auto is_official_hage_host = [](const std::string& url) {
      std::string s = url;
      const auto sp = s.find("://");
      if (sp != std::string::npos) s = s.substr(sp + 3);
      const auto slash = s.find('/');
      if (slash != std::string::npos) s = s.substr(0, slash);
      const auto colon = s.rfind(':');
      if (colon != std::string::npos) s = s.substr(0, colon);
      return s == "desk.hage.pw";
    };
    const bool official_host = is_official_hage_host(hub_url);
    // Default VPS Hub uses pinned self-signed cert until ACME DNS-01 cert is added.
    if (pin.empty() && ca_pem.empty() && official_host) {
      pin = "a41253a6d26b777e7474eecf7fa74245a582876a89aabfda8dad053dd454229f";
    }
    {
      std::lock_guard<std::mutex> lock(hage_async_state_->hub_config_mutex);
      hage_async_state_->hub_url = hub_url;
      hage_async_state_->hub_ca_pem = ca_pem;
      hage_async_state_->hub_pin_hex = pin;
      hage_async_state_->hub_access_token.clear();
      hage_async_state_->hub_refresh_token.clear();
    }
    if (official_host) {
      SetUpdateServerTlsConfig(hub_url, ca_pem);
    }
  }

  // 3. Wire TerminalService & PortForwardMux transport callbacks.
  terminal_service_.SetSendCallback(
      [this](const std::string& peer_id, const std::string& payload) {
        SendHageDeskControlFrame(peer_id, payload);
      });
  port_forward_mux_.SetSendCallback(
      [this](const std::string& peer_id, const std::string& payload) {
        SendHageDeskControlFrame(peer_id, payload);
      });
}

bool GuiRuntime::IsSelfDevice(const std::string& raw_device_id,
                              const std::string& machine_id) const {
  if (!machine_id.empty() && !local_machine_id_.empty() &&
      machine_id == local_machine_id_) {
    return true;
  }
  auto compact_digits = [](const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
      if (!std::isspace(c)) out.push_back(static_cast<char>(c));
    }
    return out;
  };
  const std::string target_id = compact_digits(raw_device_id);
  const std::string local_id = compact_digits(std::string(client_id_));
  if (!target_id.empty() && !local_id.empty() && target_id == local_id) {
    return true;
  }
  if (!target_id.empty() && !local_machine_id_.empty()) {
    std::lock_guard<std::mutex> lock(hub_devices_mutex_);
    for (const auto& d : hub_devices_) {
      if (compact_digits(d.device_id) == target_id &&
          !d.machine_id.empty() && d.machine_id == local_machine_id_) {
        return true;
      }
    }
  }
  return false;
}

bool GuiRuntime::IsSelfLanTarget(const std::string& address,
                                 unsigned port) const {
  std::string norm = address;
  while (!norm.empty() && std::isspace(static_cast<unsigned char>(norm.front()))) {
    norm.erase(norm.begin());
  }
  while (!norm.empty() && std::isspace(static_cast<unsigned char>(norm.back()))) {
    norm.pop_back();
  }
  if (norm.size() >= 2 && norm.front() == '[' && norm.back() == ']') {
    norm = norm.substr(1, norm.size() - 2);
  }
  std::string lower = norm;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (lower == "localhost" || lower == "127.0.0.1" || lower == "::1" ||
      lower == "0.0.0.0" || lower.rfind("127.", 0) == 0) {
    return true;
  }
  if (lan_) {
    for (const auto& iface : lan_->interfaces()) {
      if (iface.address == norm && port == lan_->PortFor(iface.address)) {
        return true;
      }
    }
  }
  return false;
}

std::vector<std::string> GuiRuntime::CombinedPresenceIds() const {
  std::vector<std::string> out = gallery_presence_ids_;
  for (const auto& id : hub_presence_ids_) {
    if (std::find(out.begin(), out.end(), id) == out.end()) {
      out.push_back(id);
    }
  }
  return out;
}

int GuiRuntime::SendHageDeskControlFrame(const std::string& peer_id,
                                         const std::string& json_payload) {
  {
    std::shared_lock lock(remote_sessions_mutex_);
    auto it = remote_sessions_.find(peer_id);
    if (it != remote_sessions_.end()) {
      auto props = it->second;
      MiniRtcPeerPtr* peer = props ? props->peer_ : nullptr;
      auto events = props ? props->peer_events_ : nullptr;
      if (props && peer && events && !props->closing_.load() &&
          props->connection_status_.load() ==
              MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
        auto callback = events->EnterCallback();
        if (callback) {
          const std::string label = props->control_data_label_;
          lock.unlock();
          return MiniRtcSendReliableDataFrame(
              peer, json_payload.data(), json_payload.size(), label.c_str());
        }
      }
    }
  }
  return SendControllerData(peer_id, json_payload.data(), json_payload.size(),
                            control_data_label_.c_str());
}

void GuiRuntime::SendRemoteInput(RemoteAction action, float wheel_delta, bool precise_scroll) {
  const bool mouse = action.type == ControlType::mouse;
  const bool mouse_move = mouse && action.m.flag == MouseFlag::move;
  if (!mouse && action.type != ControlType::keyboard &&
      action.type != ControlType::keyboard_state)
    return;
  const std::string& target_id = controlled_remote_id_;
  if (target_id.empty()) return;
  const bool group = gallery_group_control_id_ == target_id;
  const bool releasing = mouse
      ? action.m.flag == MouseFlag::left_up ||
        action.m.flag == MouseFlag::right_up ||
        action.m.flag == MouseFlag::middle_up
      : action.type == ControlType::keyboard
          ? action.k.flag == KeyFlag::key_up : action.ks.pressed_count == 0;
  const auto available = [](const auto& props) {
    return props && props->peer_ && !props->closing_ &&
           props->connection_status_ == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
  };
  std::shared_lock lock(remote_sessions_mutex_);
  const auto source = remote_sessions_.find(target_id);
  // A lost leader must stop new input, but its followers still need key/button
  // releases before group control is cleared by the UI.
  if (!releasing &&
      (source == remote_sessions_.end() || !available(source->second)))
    return;
  const bool wheel = mouse && (action.m.flag == MouseFlag::wheel_vertical ||
                               action.m.flag == MouseFlag::wheel_horizontal);
  if (mouse && !wheel) action.pointer_sequence = ++pointer_sequence_;
  auto message = wheel ? std::string{} : action.to_json();
  const bool swap_macos_ctrl_cmd =
      MacosModifierSwap::kSupported && !mouse && config_center_ &&
      config_center_->IsSwapMacosCtrlCmd();
  for (const auto& [id, props] : remote_sessions_) {
    if ((!group && id != target_id) || !available(props) || props->view_only_) continue;
    if (mouse && action.m.relative && !props->relative_mouse_supported_) continue;
    if (wheel) {
      const bool precise = precise_scroll && props->precise_wheel_supported_;
      const int amount = props->scroll_.Consume(action.m.flag == MouseFlag::wheel_vertical,
          wheel_delta, config_center_->GetWheelSensitivityPercent(props->device_preference_key_),
          ScrollAccumulator::Clock::now(), precise);
      if (amount == 0) continue;
      RemoteAction scaled{};
      scaled.type = ControlType::mouse;
      scaled.m = action.m;
      scaled.m.s = precise ? 0 : amount;
      scaled.m.wheel_delta = precise ? amount : 0;
#ifdef _WIN32
      if (action.m.flag == MouseFlag::wheel_horizontal) {
        std::lock_guard version_lock(props->remote_version_mutex_);
        // winit negates WM_MOUSEHWHEEL. Windows injection expects the native sign.
        if (props->remote_platform_ == HostPlatform::Windows) {
          scaled.m.s = -scaled.m.s;
        }
      }
#endif
      message = scaled.to_json();
    }
    std::string remapped_message;
    if (MacosModifierSwap::kSupported && !mouse) {
      RemoteAction remapped = action;
      bool changed;
      {
        std::lock_guard version_lock(props->remote_version_mutex_);
        changed = props->modifier_swap_.Apply(remapped,
            swap_macos_ctrl_cmd &&
                MacosModifierSwap::AppliesTo(props->remote_platform_));
      }
      if (changed) remapped_message = remapped.to_json();
    }
    const std::string& payload =
        remapped_message.empty() ? message : remapped_message;
    if (mouse) {
      std::lock_guard cursor_lock(props->remote_cursor_state_mutex_);
      props->cursor_presentation_.NoteInput(SDL_GetTicks());
    }
    // Keep Shift transitions, clicks and wheel gestures in the same reliable
    // order. Relative deltas are additive, so keep them ordered with button
    // edges as well. Only absolute hover can be superseded by a later move.
    const int result = mouse_move && !action.m.relative
        ? MiniRtcSendDataFrame(props->peer_, payload.data(), payload.size(),
                        props->data_label_.c_str())
        : MiniRtcSendReliableDataFrame(
              props->peer_, payload.data(), payload.size(),
              props->keyboard_label_.c_str());
    if (result != 0) LOG_WARN("Send remote input failed, ret={}", result);
  }
}

#ifdef _WIN32
bool GuiRuntime::SetGuiAutostart(bool enabled, std::string& error) {
  if (!enabled || shared_identity_ || !SupportsServiceAutostart())
    return config_center_->SetAutostart(enabled, error) == 0;
  if (settings_.Save() != 0) {
    error = "Cannot save local settings";
    return false;
  }

  std::unique_ptr<SharedHostIdentity> identity;
  const auto attach = [&](std::string& reason) {
    if (peer_) {
      CloseConnectionPeer();
      WaitForSessionCleanup();
    }
    bool retryable = false;
    identity = SharedHostIdentity::AttachGui(path_manager_->GetCachePath(),
        path_manager_->GetConfigPath() / "trusted-devices", false, reason, retryable);
    return identity != nullptr;
  };
  if (config_center_->SetAutostart(true, error, attach) != 0) return false;
  shared_identity_ = std::move(identity);
  managed_host_frontend_ = true;
  return true;
}

bool GuiRuntime::AttachExistingGuiIdentity(std::string& error) {
  const auto cache = path_manager_->GetCachePath();
  const auto trusted = path_manager_->GetConfigPath() / "trusted-devices";
  std::unique_ptr<SharedHostIdentity> identity;
  constexpr unsigned max_retries = 3;
  for (unsigned attempt = 0;; ++attempt) {
    bool retryable = false;
    if (!identity) {
      identity = SharedHostIdentity::AttachGui(cache, trusted, true,
                                              error, retryable);
    }
    if (identity) {
      if (config_center_->ApplySharedHostConfig(identity->HostConfig(), &retryable, true) == 0) {
        break;
      }
      error = retryable ? "Cannot save shared host configuration"
                        : "Invalid shared host configuration";
    }
    if (!retryable || attempt == max_retries) {
      LOG_ERROR("Cannot load the machine identity: {}", error);
      return false;
    }
    // Keep the GUI attached while retrying a config save. A process restart
    // would lose both the claim and the retry budget.
    std::this_thread::sleep_for(std::chrono::milliseconds(250u << attempt));
  }
  // An older failed first enable may have left only the snapshot. Always
  // import its credentials and restrictions before allowing a local peer.
  // A successfully configured machine keeps its host even after a disable.
  std::optional<bool> preference;
  std::optional<DWORD> version;
  const bool incomplete_setup = QueryUnattendedPreference(preference) &&
      QuerySharedIdentityVersion(version) && preference != true &&
      (!preference.has_value() || !version.has_value());
  if (incomplete_setup) {
    const auto service = platform::SiblingExecutablePath(L"hagedesk_service.exe");
    if (QueryCrossDeskServiceRegistration(service.wstring()) != ServiceRegistrationState::current ||
        !StartAndWaitForCrossDeskService()) {
      LOG_WARN("Incomplete unattended setup; using the standalone peer with the imported profile");
      return true;  // Release the GUI owner before opening the standalone peer.
    }
  } else {
    StartCrossDeskService();
  }
  shared_identity_ = std::move(identity);
  managed_host_frontend_ = true;
  return true;
}
#endif

bool GuiRuntime::PublishSharedIdentity(bool include_config) {
#ifdef _WIN32
  if (managed_host_frontend_) {
    if (!include_config) return true;
    pending_local_config_ =
        {{"op", "config"}, {"config", config_center_->ExportSharedHostConfig()},
         {"privacy_on_connect", config_center_->IsEnablePrivacyScreen()},
         {"request", ++next_local_config_request_}};
    local_config_sent_ = false;
    return true;  // Tick sends after startup/reattachment; errors return to the UI.
  }
  if (shared_identity_) {
    local_host_profile_dirty_ = true;
    std::string error;
    if (!shared_identity_->Publish(include_config ? config_center_->ExportSharedHostConfig()
                                                 : std::string{}, error)) {
      LOG_ERROR("Cannot synchronize the shared device identity: {}", error);
      return false;
    }
  }
#else
  (void)include_config;
#endif
  return true;
}

int GuiRuntime::CreateConnectionPeer() {
  // The managed frontend peer is a local IPC proxy and never calls MiniRtcInit.
  if (!managed_host_frontend_ && !IdConnectionsAllowed()) return 0;
  if (!managed_host_frontend_ && !config_center_->HasValidSignalingProxy()) {
    signal_status_ = MiniRtcSignalStatus::MiniRtcSignalFailed;
    return -1;
  }
  // Tick retries after the old peer's leave notification and socket shutdown.
  if (connection_peer_cleanup_.valid()) return 0;
  {
    std::unique_lock lock(remote_sessions_mutex_);
    peer_events_ = std::make_shared<PeerEventHandler>(*this, unattended_host_ ? nullptr : thumbnail_);
  }
  params_.use_cfg_file = false;

  std::string signal_server_ip;
  int signal_server_port;

  if (config_center_->IsSelfHosted()) {
    signal_server_ip = config_center_->GetSignalServerHost();
    signal_server_port = config_center_->GetSignalServerPort();

    std::string current_self_hosted_ip = config_center_->GetSignalServerHost();
    bool use_cached_id = false;
#if defined(__linux__) && !defined(__OHOS__)
    try {
      use_cached_id = settings_.LoadCachedSelfHostedIdentity();
    } catch (const std::system_error&) {
      // Keep the cached identity and avoid requesting a replacement identity
      // when its file is temporarily inaccessible. SettingsManager logs why.
      return -1;
    }
#else
    use_cached_id = settings_.LoadCachedSelfHostedIdentity();
#endif
    if (!use_cached_id) {
      LOG_INFO(
          "secure_cache_v2.enc not found, will use empty id to get new id from "
          "server");
    }

    if (use_cached_id && strlen(self_hosted_id_) > 0) {
      memset(&self_hosted_user_id_, 0, sizeof(self_hosted_user_id_));
      strncpy(self_hosted_user_id_, self_hosted_id_,
              sizeof(self_hosted_user_id_) - 1);
      self_hosted_user_id_[sizeof(self_hosted_user_id_) - 1] = '\0';
      params_.user_id = self_hosted_user_id_;
    } else {
      memset(&self_hosted_user_id_, 0, sizeof(self_hosted_user_id_));
      params_.user_id = self_hosted_user_id_;
      LOG_INFO(
          "Using empty id for self-hosted server, server will assign new id");
    }
  } else {
    signal_server_ip = config_center_->GetDefaultServerHost();
    signal_server_port = config_center_->GetDefaultSignalServerPort();
    settings_.ActivateCachedPublicIdentity();
    params_.user_id = client_id_with_password_;
  }

  const bool self_hosted = config_center_->IsSelfHosted();
  const std::string pending_identity =
      settings_.PendingPasswordChangeIdentity(
          self_hosted, signal_server_ip, signal_server_port);
  bool try_pending_identity = false;
  {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    if (pending_identity.empty()) {
      credential_recovery_in_progress_ = false;
      credential_recovery_attempt_pending_ = false;
      credential_recovery_action_ = CredentialRecoveryAction::Idle;
    } else if (!credential_recovery_in_progress_) {
      credential_recovery_in_progress_ = true;
      credential_recovery_attempt_pending_ = true;
      LOG_INFO("Recovering an interrupted password change");
    }
    try_pending_identity = credential_recovery_in_progress_ &&
                           credential_recovery_attempt_pending_ &&
                           !pending_identity.empty();
  }

  const char *active_identity =
      self_hosted ? self_hosted_user_id_ : client_id_with_password_;
#if defined(__linux__) && !defined(__OHOS__)
  // Publish the committed identity; an unconfirmed recovery credential must
  // not be advertised as the current connection password.
  HeadlessConsole::Instance().SetIdentity(active_identity);
#endif
  const std::string login_identity =
      try_pending_identity ? pending_identity : std::string(active_identity);
  std::memset(connection_login_identity_, 0,
              sizeof(connection_login_identity_));
  std::strncpy(connection_login_identity_, login_identity.c_str(),
               sizeof(connection_login_identity_) - 1);
  params_.user_id = connection_login_identity_;

  // self hosted server config
  strncpy(signal_server_ip_self_, config_center_->GetSignalServerHost().c_str(),
          sizeof(signal_server_ip_self_) - 1);
  signal_server_ip_self_[sizeof(signal_server_ip_self_) - 1] = '\0';
  int signal_port = config_center_->GetSignalServerPort();
  if (signal_port > 0) {
    strncpy(signal_server_port_self_, std::to_string(signal_port).c_str(),
            sizeof(signal_server_port_self_) - 1);
    signal_server_port_self_[sizeof(signal_server_port_self_) - 1] = '\0';
  } else {
    signal_server_port_self_[0] = '\0';
  }
  // peer config
  strncpy((char *)params_.signal_server_ip, signal_server_ip.c_str(),
          sizeof(params_.signal_server_ip) - 1);
  params_.signal_server_ip[sizeof(params_.signal_server_ip) - 1] = '\0';
  params_.signal_server_port = signal_server_port;
  // MiniRTC selects the available hardware backend and falls back to software.
  params_.hardware_acceleration = true;
#if defined(_WIN32) || (defined(__linux__) && !defined(__OHOS__)) || defined(__APPLE__)
  // Retain decoder textures or pooled planes for presentation. Snapshots and
  // renderers without native interop can still request packed CPU NV12.
  params_.native_video_output = true;
#else
  params_.native_video_output = false;
#endif
  preferred_video_codec_ = config_center_->GetPreferredVideoCodec();
  params_.turn_mode = static_cast<MiniRtcTurnMode>(config_center_->GetTurnMode());
  params_.direct_start_bitrate_bps = config_center_->GetDirectStartBitrateBps();
  params_.relay_start_bitrate_bps = config_center_->GetRelayStartBitrateBps();
  params_.relay_max_bitrate_bps = config_center_->GetRelayMaxBitrateBps();
  params_.disable_receiver_padding_probing =
      config_center_->IsReceiverPaddingProbingDisabled();
  params_.enable_srtp = config_center_->IsEnableSrtp();
  params_.desktop_encoding_mode = config_center_->GetDesktopEncodingMode();
  params_.video_content_type = MiniRtcVideoContentType::ScreenContent;
  // Bootstrap outgoing media with fixed defaults. Live overrides come only
  // from the authorized controller and apply to its connection on this host.
  params_.video_quality = MiniRtcVideoQuality::MiniRtcVideoQualityHigh;
  params_.video_frame_rate = 60;
  params_.video_degradation_preference =
      MiniRtcVideoDegradationPreference::Balanced;
  MiniRtcSetCustomTlsTrust(config_center_->GetTlsCustomCaPem().c_str(),
                           config_center_->GetTlsSpkiPinSha256().c_str());
  params_.on_receive_video_buffer = nullptr;
  params_.on_receive_audio_buffer = PeerEventHandler::OnReceiveAudioBuffer;
  params_.on_receive_data_buffer = PeerEventHandler::OnReceiveDataBuffer;

  params_.on_signal_status = PeerEventHandler::OnSignalStatus;
  params_.on_signal_message = PeerEventHandler::OnSignalMessage;
  params_.on_signal_exchange = PeerEventHandler::OnSignalExchange;
  params_.on_connection_status = PeerEventHandler::OnConnectionStatus;
  params_.on_net_status_report = PeerEventHandler::OnNetStatusReport;

  params_.user_data = peer_events_.get();

  // The previous peer may have left a terminal status behind. Reset it before
  // Init() starts emitting callbacks for the newly selected server.
  signal_connected_ = false;
  device_presence_cache_.SetSignalConnected(false);
  need_to_send_recent_connections_ = true;
  signal_status_ = MiniRtcSignalStatus::MiniRtcSignalConnecting;

  // Complete slow headless display setup before connecting to signaling.
  if (unattended_host_ && devices_.EnsureCaptureReady() != 0) return -1;
  {
    std::unique_lock lock(remote_sessions_mutex_);
    peer_ = MiniRtcCreatePeerWithSignalingProxy(&params_, dll_log_path_.c_str(),
        preferred_video_codec_, managed_host_frontend_ ? "" : config_center_->GetSignalingProxy().c_str());
  }
  if (peer_) {
    LOG_INFO("Create peer instance successful");
    LOG_DEBUG("Local client id: [{}]", client_id_);
#ifdef _WIN32
    if (managed_host_frontend_) {
      if (!local_host_) local_host_ = std::make_shared<LocalHostChannel>(false);
      std::weak_ptr<LocalHostChannel> channel = local_host_;
      BindLocalPeer(peer_, [this, channel](nlohmann::json message) {
        if (message.contains("id")) {
          std::lock_guard lock(local_host_state_mutex_);
          const auto found = mirrored_controllers_.find(message.at("id").get<std::string>());
          if (found == mirrored_controllers_.end()) return false;
          message["epoch"] = found->second;
        }
        const auto connection = channel.lock();
        return connection && connection->Send(message);
      });
      local_host_->Send({{"op", "hello"},
          {"privacy_on_connect", config_center_->IsEnablePrivacyScreen()},
          {"privacy_requested", privacy_.Requested() || config_center_->IsEnablePrivacyScreen()}});
      LOG_INFO("GUI waiting for persistent host status");
      return 0;
    }
#endif

    // An incoming connection snapshots the stream names as soon as signaling
    // starts. Register them before Init can deliver the first join.
    devices_.EnsureCaptureReady();
    RegisterStreams(peer_, std::max<size_t>(1, devices_.display_info_list().size()));
    MiniRtcAddDataStream(peer_, web_clipboard::kStream, true);
    const auto announcement_cache = path_manager_->GetCachePath() / "announcement_catalog";
    const auto utf8 = announcement_cache.u8string();
    MiniRtcSetAnnouncementCacheDirectory(peer_, std::string(utf8.begin(), utf8.end()).c_str());
    const int ret = MiniRtcInit(peer_);
    if (ret == 0) LOG_INFO("Peer initialization finished");
    return ret;
  }
  LOG_ERROR("Create peer instance failed");
  return -1;
}

void GuiRuntime::ReloadRecentConnections() {
  int ret = thumbnail_->LoadThumbnail(recent_connections_);
  if (!ret) {
    LOG_INFO("Load recent connection thumbnails");
  }
  reload_recent_connections_ = false;

  recent_connection_ids_.clear();
  for (const auto &conn : recent_connections_) {
    if (conn.second.controller_id.empty() && conn.second.lan.address.empty())
      recent_connection_ids_.push_back(conn.first);
  }
  need_to_send_recent_connections_ = true;
}

void GuiRuntime::QueueIncomingHistory(const IncomingHistory& history) {
  // Called under connection_status_mutex_. Several simultaneous LAN sessions
  // can originate from one IP address. Only the latest admission owns its row.
  auto& pending = pending_controller_history_[{history.store, history.record.remote_id}];
  if (pending.generation <= history.generation) pending = history;
}

void GuiRuntime::FlushIncomingHistory() {
  decltype(pending_controller_history_) pending;
  {
    std::unique_lock lock(connection_status_mutex_);
    pending.swap(pending_controller_history_);
  }
  for (const auto& [_, history] : pending) {
    if (history.store->SaveIncomingConnection(history.record, history.generation) != 0)
      LOG_ERROR("Failed to save incoming connection");
    else if (history.store == thumbnail_)
      reload_recent_connections_ = true;
  }
}

void GuiRuntime::HandleRecentConnections() {
  FlushIncomingHistory();
  if (thumbnail_ && session_cleanup_tasks_.empty()) {
    std::vector<std::shared_ptr<RemoteSession>> sessions;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      for (const auto& [_, props] : remote_sessions_)
        if (props && !props->closing_ && props->was_connected_ &&
            props->recent_connection_dirty_.exchange(false))
          sessions.push_back(props);
    }
    for (const auto& props : sessions) {
      std::string host_name;
      HostPlatform platform;
      {
        std::lock_guard lock(props->remote_version_mutex_);
        host_name = props->remote_host_name_;
        platform = props->recent_platform_;
      }
      // Record a successful connection before a preview or host info arrives.
      // The close path still updates its final thumbnail. Remember password
      // controls only credential storage, not whether this device is listed.
      const auto direct = props->lan_session_;
      const Thumbnail::LanTarget target =
          direct ? Thumbnail::LanTarget{direct->target.address,
                                        direct->target.port,
                                        direct->channel->peer_fingerprint}
                 : Thumbnail::LanTarget{};
      const auto& record_id = props->DeviceRecordId();
      if (props->history_store_ && props->history_store_->SaveToThumbnail(
              nullptr, 0, 0, record_id, host_name,
              props->remember_password_ ? props->remote_password_ : "",
              platform, direct ? &target : nullptr, props->history_generation_,
              props->history_password_revision_) == 0)
        reload_recent_connections_ = true;
      else
        LOG_ERROR("Failed to save recent connection");
    }
  }
  if (session_cleanup_tasks_.empty() && reload_recent_connections_ && thumbnail_) {
    uint32_t now_time = SDL_GetTicks();
    if (now_time - recent_connection_image_save_time_ >= 50) {
      ReloadRecentConnections();
    }
  }
}
} // namespace crossdesk
