#ifndef _HAGEDESK_TERMINAL_SERVICE_H_
#define _HAGEDESK_TERMINAL_SERVICE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace hagedesk {

// Ported architecture from RustDesk terminal_service.rs:
// - Up to 100 persistent concurrent terminal sessions per host
// - 8 KB output replay ring buffer on reconnect
// - Real Windows ConPTY (CreatePseudoConsole) backend
class TerminalService {
 public:
  static constexpr size_t kMaxSessions = 100;
  static constexpr size_t kReplayBufferBytes = 8 * 1024;

  // Callback invoked whenever a terminal produces output or exits.
  // JSON message is ready to send over CrossDesk's reliable control channel.
  using SendFrameCallback =
      std::function<void(const std::string& remote_id, const std::string& json_payload)>;

  TerminalService();
  ~TerminalService();

  void SetSendCallback(SendFrameCallback cb);

  // Handles an incoming `{"type":"hage_terminal", ...}` JSON payload from
  // controller `remote_id`. Returns true if recognized.
  bool HandleHostMessage(const std::string& remote_id,
                         const std::string& json_payload);

  // Close all sessions owned by a disconnected controller (optional; persistent
  // sessions may also be kept alive for reconnect replay).
  void DetachController(const std::string& remote_id);
  void ShutdownAll();

 private:
  struct Session;
  std::shared_ptr<Session> CreateSession(const std::string& session_id,
                                         const std::string& owner_remote_id,
                                         int cols, int rows,
                                         const std::string& shell_override);
  void ReapStoppedSessions();
  void EmitFrame(const std::string& remote_id, const std::string& op,
                 const std::string& session_id, const std::string& data_b64,
                 int exit_code = 0, const std::string& error_text = {});

  mutable std::mutex mutex_;
  SendFrameCallback send_cb_;
  std::unordered_map<std::string, std::shared_ptr<Session>> sessions_;
};

// Base64 helpers shared by TerminalService, PortForwardMux, and ClipboardImage.
std::string Base64EncodeBytes(const uint8_t* data, size_t len);
std::vector<uint8_t> Base64DecodeBytes(const std::string& b64);

}  // namespace hagedesk

#endif
