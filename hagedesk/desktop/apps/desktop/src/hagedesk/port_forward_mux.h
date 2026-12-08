#ifndef _HAGEDESK_PORT_FORWARD_MUX_H_
#define _HAGEDESK_PORT_FORWARD_MUX_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace hagedesk {

struct PortForwardRule {
  int local_port = 0;
  std::string remote_host = "127.0.0.1";
  int remote_port = 0;
  bool active = false;
};

// Ported flow-control architecture from RustDesk src/port_forward_mux.rs:
//   MAX_CHANNELS = 256, CHANNEL_WINDOW = 256 KB, INITIAL_WINDOW = 64 KB
class PortForwardMux {
 public:
  static constexpr size_t kMaxChannels = 256;
  static constexpr int32_t kChannelWindow = 256 * 1024;
  static constexpr int32_t kInitialWindow = 64 * 1024;
  static constexpr int32_t kWindowUpdateThreshold = 32 * 1024;

  using SendFrameCallback =
      std::function<void(const std::string& peer_id, const std::string& json_payload)>;

  PortForwardMux();
  ~PortForwardMux();

  void SetSendCallback(SendFrameCallback cb);

  // Controller-side: listen on 127.0.0.1:local_port and tunnel accepted TCP
  // connections to peer_id's remote_host:remote_port over reliable data channel.
  bool StartLocalForward(const std::string& peer_id, int local_port,
                         const std::string& remote_host, int remote_port);
  void StopLocalForward(int local_port);
  std::vector<PortForwardRule> ListRules() const;

  // Handle incoming `{"type":"hage_tunnel", ...}`.
  // `allow_inbound_open` MUST be false on controller sessions so a remote host
  // cannot open arbitrary TCP connections inside the viewer's LAN (reverse SSRF).
  bool HandleFrame(const std::string& peer_id, const std::string& json_payload,
                   bool allow_inbound_open = false);

  void DisconnectPeer(const std::string& peer_id);
  void ShutdownAll();

 private:
  struct Channel;
  struct Listener;

  static std::string ChannelKey(const std::string& peer_id, uint32_t channel_id);
  void StartReaderThread(std::shared_ptr<Channel> ch);
  void EmitFrame(const std::string& peer_id, const std::string& op,
                 uint32_t channel_id, const std::string& data_b64 = {},
                 int32_t window_delta = 0, const std::string& host = {},
                 int port = 0);

  mutable std::mutex mutex_;
  std::atomic<bool> shutting_down_{false};
  std::atomic<int> active_connects_{0};
  SendFrameCallback send_cb_;
  std::atomic<uint32_t> next_channel_id_{1};
  std::unordered_map<std::string, std::shared_ptr<Channel>> channels_;
  std::unordered_map<int, std::shared_ptr<Listener>> listeners_;
};

}  // namespace hagedesk

#endif
