#include "port_forward_mux.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSock = INVALID_SOCKET;
inline void ShutdownAndCloseSocket(NativeSocket s) {
  if (s != INVALID_SOCKET) {
    shutdown(s, SD_BOTH);
    closesocket(s);
  }
}
inline bool SetNonBlocking(NativeSocket s, bool non_blocking) {
  u_long mode = non_blocking ? 1UL : 0UL;
  return ioctlsocket(s, FIONBIO, &mode) == 0;
}
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using NativeSocket = int;
constexpr NativeSocket kInvalidSock = -1;
inline void ShutdownAndCloseSocket(NativeSocket s) {
  if (s >= 0) {
    shutdown(s, SHUT_RDWR);
    close(s);
  }
}
inline bool SetNonBlocking(NativeSocket s, bool non_blocking) {
  int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return false;
  return fcntl(s, F_SETFL, non_blocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
}
#endif

#include "rd_log.h"
#include "terminal_service.h"

namespace hagedesk {
using crossdesk::get_logger;
namespace {
using json = nlohmann::json;

void EnsureSocketsInit() {
#ifdef _WIN32
  static std::once_flag once;
  std::call_once(once, [] {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
  });
#endif
}

bool IsValidTargetHost(const std::string& host) {
  if (host.empty() || host.size() > 253) return false;
  for (unsigned char c : host) {
    if (c < 33 || c >= 127) return false;
  }
  return true;
}

NativeSocket ConnectTcpWithTimeout(const std::string& host, int port,
                                   int timeout_ms,
                                   const std::atomic<bool>& cancel_flag) {
  EnsureSocketsInit();
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  const std::string port_str = std::to_string(port);
  if (getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
    return kInvalidSock;
  }
  NativeSocket connected = kInvalidSock;
  for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
    if (cancel_flag.load(std::memory_order_acquire)) break;
    NativeSocket sock = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (sock == kInvalidSock) continue;
    SetNonBlocking(sock, true);
    int rc = connect(sock, p->ai_addr, static_cast<int>(p->ai_addrlen));
    if (rc == 0) {
      SetNonBlocking(sock, false);
      connected = sock;
      break;
    }
#ifdef _WIN32
    const int err = WSAGetLastError();
    const bool in_progress = (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS);
#else
    const bool in_progress = (errno == EINPROGRESS);
#endif
    if (in_progress) {
      int elapsed = 0;
      constexpr int kSliceMs = 200;
      bool ready = false;
      while (elapsed < timeout_ms &&
             !cancel_flag.load(std::memory_order_acquire)) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = kSliceMs * 1000;
        const int sel = select(static_cast<int>(sock) + 1, nullptr, &wfds,
                               nullptr, &tv);
        if (sel > 0) {
          int so_err = 0;
          socklen_t len = sizeof(so_err);
          if (getsockopt(sock, SOL_SOCKET, SO_ERROR,
                         reinterpret_cast<char*>(&so_err), &len) == 0 &&
              so_err == 0) {
            ready = true;
          }
          break;
        }
        if (sel < 0) break;
        elapsed += kSliceMs;
      }
      if (ready) {
        SetNonBlocking(sock, false);
        connected = sock;
        break;
      }
    }
    ShutdownAndCloseSocket(sock);
  }
  freeaddrinfo(res);
  return connected;
}
}  // namespace

struct PortForwardMux::Channel {
  uint32_t id = 0;
  std::string peer_id;
  std::string map_key;
  std::mutex sock_mutex;
  NativeSocket sock = kInvalidSock;
  bool connecting = false;
  std::vector<std::vector<uint8_t>> pending_writes;
  size_t pending_write_bytes = 0;
  std::atomic<bool> open{true};
  std::mutex window_mutex;
  std::condition_variable window_cv;
  int32_t send_window = kInitialWindow;
  int32_t unacked_recv = 0;
  std::mutex join_mutex;
  std::thread reader_thread;

  ~Channel() { Close(); }

  void Close() {
    {
      std::lock_guard<std::mutex> wl(window_mutex);
      open.store(false, std::memory_order_release);
    }
    window_cv.notify_all();
    NativeSocket local_sock = kInvalidSock;
    {
      std::lock_guard<std::mutex> sl(sock_mutex);
      connecting = false;
      pending_writes.clear();
      pending_write_bytes = 0;
      local_sock = std::exchange(sock, kInvalidSock);
    }
    if (local_sock != kInvalidSock) {
      ShutdownAndCloseSocket(local_sock);
    }
    std::lock_guard<std::mutex> jl(join_mutex);
    if (reader_thread.joinable()) {
      if (reader_thread.get_id() != std::this_thread::get_id()) {
        reader_thread.join();
      } else {
        reader_thread.detach();
      }
    }
  }
};

struct PortForwardMux::Listener {
  PortForwardRule rule;
  std::string peer_id;
  std::mutex sock_mutex;
  NativeSocket listen_sock = kInvalidSock;
  std::atomic<bool> running{true};
  std::mutex join_mutex;
  std::thread accept_thread;

  ~Listener() { Stop(); }

  void Stop() {
    running.store(false, std::memory_order_release);
    NativeSocket local_sock = kInvalidSock;
    {
      std::lock_guard<std::mutex> sl(sock_mutex);
      local_sock = std::exchange(listen_sock, kInvalidSock);
    }
    if (local_sock != kInvalidSock) {
      ShutdownAndCloseSocket(local_sock);
    }
    std::lock_guard<std::mutex> jl(join_mutex);
    if (accept_thread.joinable()) {
      if (accept_thread.get_id() != std::this_thread::get_id()) {
        accept_thread.join();
      } else {
        accept_thread.detach();
      }
    }
  }
};

PortForwardMux::PortForwardMux() { EnsureSocketsInit(); }
PortForwardMux::~PortForwardMux() { ShutdownAll(); }

std::string PortForwardMux::ChannelKey(const std::string& peer_id,
                                       uint32_t channel_id) {
  return peer_id + "#" + std::to_string(channel_id);
}

void PortForwardMux::SetSendCallback(SendFrameCallback cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  send_cb_ = std::move(cb);
}

void PortForwardMux::EmitFrame(const std::string& peer_id,
                               const std::string& op, uint32_t channel_id,
                               const std::string& data_b64,
                               int32_t window_delta, const std::string& host,
                               int port) {
  SendFrameCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    cb = send_cb_;
  }
  if (!cb || peer_id.empty()) return;
  json j = {{"type", "hage_tunnel"}, {"op", op}, {"ch", channel_id}};
  if (!data_b64.empty()) j["data_b64"] = data_b64;
  if (window_delta > 0) j["win"] = window_delta;
  if (!host.empty()) j["host"] = host;
  if (port > 0) j["port"] = port;
  cb(peer_id, j.dump());
}

void PortForwardMux::StartReaderThread(std::shared_ptr<Channel> ch) {
  std::weak_ptr<Channel> weak_ch = ch;
  ch->reader_thread = std::thread([this, weak_ch]() {
    std::vector<uint8_t> buf(16384);
    for (;;) {
      auto c = weak_ch.lock();
      if (!c || !c->open.load(std::memory_order_acquire)) break;
      {
        std::unique_lock<std::mutex> wl(c->window_mutex);
        c->window_cv.wait(wl, [&] {
          return !c->open.load(std::memory_order_acquire) || c->send_window > 0;
        });
        if (!c->open.load(std::memory_order_acquire)) break;
      }
      NativeSocket s = kInvalidSock;
      {
        std::lock_guard<std::mutex> sl(c->sock_mutex);
        s = c->sock;
      }
      if (s == kInvalidSock) break;
      const int n = recv(s, reinterpret_cast<char*>(buf.data()),
                         static_cast<int>(buf.size()), 0);
      if (n <= 0) {
        {
          std::lock_guard<std::mutex> wl(c->window_mutex);
          c->open.store(false, std::memory_order_release);
        }
        c->window_cv.notify_all();
        EmitFrame(c->peer_id, "close", c->id);
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = channels_.find(c->map_key);
        if (it != channels_.end() && it->second == c) {
          channels_.erase(it);
        }
        break;
      }
      {
        std::lock_guard<std::mutex> wl(c->window_mutex);
        c->send_window -= n;
      }
      EmitFrame(c->peer_id, "data", c->id,
                Base64EncodeBytes(buf.data(), static_cast<size_t>(n)));
    }
  });
}

bool PortForwardMux::StartLocalForward(const std::string& peer_id,
                                       int local_port,
                                       const std::string& remote_host,
                                       int remote_port) {
  if (shutting_down_.load(std::memory_order_acquire) || peer_id.empty() ||
      local_port <= 0 || local_port > 65535 || remote_port <= 0 ||
      remote_port > 65535 || !IsValidTargetHost(remote_host)) {
    return false;
  }
  StopLocalForward(local_port);

  NativeSocket sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (sock == kInvalidSock) return false;
  int opt = 1;
  setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt),
             sizeof(opt));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(local_port));
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      listen(sock, 32) != 0) {
    ShutdownAndCloseSocket(sock);
    LOG_WARN("PortForwardMux: failed to bind 127.0.0.1:{}", local_port);
    return false;
  }

  auto ln = std::make_shared<Listener>();
  ln->rule = {local_port, remote_host, remote_port, true};
  ln->peer_id = peer_id;
  ln->listen_sock = sock;

  std::weak_ptr<Listener> weak_ln = ln;
  ln->accept_thread = std::thread([this, weak_ln]() {
    for (;;) {
      auto l = weak_ln.lock();
      if (!l || !l->running.load(std::memory_order_acquire) ||
          shutting_down_.load(std::memory_order_acquire)) {
        break;
      }
      NativeSocket lsock = kInvalidSock;
      {
        std::lock_guard<std::mutex> sl(l->sock_mutex);
        lsock = l->listen_sock;
      }
      if (lsock == kInvalidSock) break;
      NativeSocket client = accept(lsock, nullptr, nullptr);
      if (client == kInvalidSock) {
        if (!l->running.load(std::memory_order_acquire) ||
            shutting_down_.load(std::memory_order_acquire)) {
          break;
        }
        continue;
      }
      uint32_t cid = 0;
      std::shared_ptr<Channel> ch;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutting_down_.load(std::memory_order_acquire) ||
            channels_.size() >= kMaxChannels) {
          ShutdownAndCloseSocket(client);
          continue;
        }
        cid = next_channel_id_.fetch_add(1);
        if (cid == 0) cid = next_channel_id_.fetch_add(1);
        ch = std::make_shared<Channel>();
        ch->id = cid;
        ch->peer_id = l->peer_id;
        ch->map_key = ChannelKey(l->peer_id, cid);
        ch->sock = client;
        channels_[ch->map_key] = ch;
      }
      EmitFrame(l->peer_id, "open", cid, "", 0, l->rule.remote_host,
                l->rule.remote_port);
      StartReaderThread(ch);
    }
  });

  bool registered = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!shutting_down_.load(std::memory_order_acquire)) {
      listeners_[local_port] = ln;
      registered = true;
    }
  }
  if (!registered) {
    ln->Stop();
    return false;
  }
  LOG_INFO("PortForwardMux: forwarding 127.0.0.1:{} -> {}:{} via {}",
           local_port, remote_host, remote_port, peer_id);
  return true;
}

void PortForwardMux::StopLocalForward(int local_port) {
  std::shared_ptr<Listener> ln;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = listeners_.find(local_port);
    if (it != listeners_.end()) {
      ln = std::move(it->second);
      listeners_.erase(it);
    }
  }
  if (ln) ln->Stop();
}

std::vector<PortForwardRule> PortForwardMux::ListRules() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<PortForwardRule> out;
  out.reserve(listeners_.size());
  for (const auto& [_, ln] : listeners_) {
    out.push_back(ln->rule);
  }
  return out;
}

bool PortForwardMux::HandleFrame(const std::string& peer_id,
                                 const std::string& json_payload,
                                 bool allow_inbound_open) {
  const auto j = json::parse(json_payload, nullptr, false);
  if (!j.is_object() || j.value("type", std::string()) != "hage_tunnel") {
    return false;
  }
  const std::string op = j.value("op", std::string());
  const uint32_t cid = j.value("ch", uint32_t{0});
  if (cid == 0 || peer_id.empty()) return true;
  const std::string key = ChannelKey(peer_id, cid);

  if (op == "open") {
    if (!allow_inbound_open ||
        shutting_down_.load(std::memory_order_acquire)) {
      EmitFrame(peer_id, "close", cid);
      return true;
    }
    const std::string host = j.value("host", std::string("127.0.0.1"));
    const int port = j.value("port", 0);
    if (port <= 0 || port > 65535 || !IsValidTargetHost(host)) {
      EmitFrame(peer_id, "close", cid);
      return true;
    }
    std::shared_ptr<Channel> ch;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!shutting_down_.load(std::memory_order_acquire) &&
          channels_.size() < kMaxChannels && channels_.count(key) == 0 &&
          active_connects_.load(std::memory_order_acquire) < 32) {
        ch = std::make_shared<Channel>();
        ch->id = cid;
        ch->peer_id = peer_id;
        ch->map_key = key;
        ch->connecting = true;
        channels_[key] = ch;
      }
    }
    if (!ch) {
      EmitFrame(peer_id, "close", cid);
      return true;
    }
    // Perform TCP connect asynchronously off the WebRTC DataChannel thread
    // with a bounded 5-second timeout so unreachable targets never freeze media/input.
    // Early "data" frames arriving before connect completes are buffered in-order
    // on `ch->pending_writes` and flushed immediately once connected.
    active_connects_.fetch_add(1, std::memory_order_acq_rel);
    std::thread([this, ch, peer_id, cid, key, host, port]() {
      struct Guard {
        std::atomic<int>& counter;
        ~Guard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
      } guard{active_connects_};

      NativeSocket sock =
          ConnectTcpWithTimeout(host, port, 5000, shutting_down_);
      if (sock == kInvalidSock ||
          shutting_down_.load(std::memory_order_acquire) ||
          !ch->open.load(std::memory_order_acquire)) {
        if (sock != kInvalidSock) ShutdownAndCloseSocket(sock);
        {
          std::lock_guard<std::mutex> lock(mutex_);
          auto it = channels_.find(key);
          if (it != channels_.end() && it->second == ch) channels_.erase(it);
        }
        ch->Close();
        EmitFrame(peer_id, "close", cid);
        return;
      }

      // Drain any early buffered client writes in strict FIFO order before
      // clearing `connecting` so subsequent HandleFrame("data") writes never
      // overtake buffered chunks.
      size_t flushed_bytes = 0;
      bool write_ok = true;
      for (;;) {
        std::vector<std::vector<uint8_t>> batch;
        {
          std::lock_guard<std::mutex> sl(ch->sock_mutex);
          if (!ch->open.load(std::memory_order_acquire)) {
            write_ok = false;
            break;
          }
          if (ch->pending_writes.empty()) {
            ch->sock = sock;
            ch->connecting = false;
            ch->pending_write_bytes = 0;
            break;
          }
          batch.swap(ch->pending_writes);
          ch->pending_write_bytes = 0;
        }
        for (const auto& chunk : batch) {
          size_t off = 0;
          while (off < chunk.size()) {
            const int sent = send(
                sock, reinterpret_cast<const char*>(chunk.data() + off),
                static_cast<int>(chunk.size() - off), 0);
            if (sent <= 0) {
              write_ok = false;
              break;
            }
            off += static_cast<size_t>(sent);
            flushed_bytes += static_cast<size_t>(sent);
          }
          if (!write_ok) break;
        }
        if (!write_ok) break;
      }

      if (!write_ok) {
        ShutdownAndCloseSocket(sock);
        {
          std::lock_guard<std::mutex> lock(mutex_);
          auto it = channels_.find(key);
          if (it != channels_.end() && it->second == ch) channels_.erase(it);
        }
        ch->Close();
        EmitFrame(peer_id, "close", cid);
        return;
      }

      if (flushed_bytes > 0) {
        int32_t ack = 0;
        {
          std::lock_guard<std::mutex> wl(ch->window_mutex);
          ch->unacked_recv += static_cast<int32_t>(flushed_bytes);
          if (ch->unacked_recv >= kWindowUpdateThreshold) {
            ack = ch->unacked_recv;
            ch->unacked_recv = 0;
          }
        }
        if (ack > 0) {
          EmitFrame(peer_id, "window", cid, "", ack);
        }
      }
      StartReaderThread(ch);
    }).detach();
    return true;
  }

  std::shared_ptr<Channel> ch;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = channels_.find(key);
    if (it != channels_.end()) ch = it->second;
  }
  if (!ch) return true;

  if (op == "data") {
    const auto bytes = Base64DecodeBytes(j.value("data_b64", std::string()));
    if (!bytes.empty() && ch->open.load(std::memory_order_acquire)) {
      NativeSocket s = kInvalidSock;
      bool buffered = false;
      bool overflow = false;
      {
        std::lock_guard<std::mutex> sl(ch->sock_mutex);
        if (ch->connecting) {
          if (ch->pending_write_bytes + bytes.size() <=
              static_cast<size_t>(kChannelWindow)) {
            ch->pending_write_bytes += bytes.size();
            ch->pending_writes.push_back(bytes);
            buffered = true;
          } else {
            overflow = true;
          }
        } else {
          s = ch->sock;
        }
      }
      if (overflow) {
        {
          std::lock_guard<std::mutex> lock(mutex_);
          auto it = channels_.find(key);
          if (it != channels_.end() && it->second == ch) channels_.erase(it);
        }
        ch->Close();
        EmitFrame(peer_id, "close", cid);
        return true;
      }
      if (buffered) return true;
      if (s == kInvalidSock) return true;
      size_t off = 0;
      while (off < bytes.size()) {
        const int sent = send(
            s, reinterpret_cast<const char*>(bytes.data() + off),
            static_cast<int>(bytes.size() - off), 0);
        if (sent <= 0) {
          {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = channels_.find(key);
            if (it != channels_.end() && it->second == ch) channels_.erase(it);
          }
          ch->Close();
          EmitFrame(peer_id, "close", cid);
          return true;
        }
        off += static_cast<size_t>(sent);
      }
      int32_t ack = 0;
      {
        std::lock_guard<std::mutex> wl(ch->window_mutex);
        ch->unacked_recv += static_cast<int32_t>(bytes.size());
        if (ch->unacked_recv >= kWindowUpdateThreshold) {
          ack = ch->unacked_recv;
          ch->unacked_recv = 0;
        }
      }
      if (ack > 0) {
        EmitFrame(peer_id, "window", cid, "", ack);
      }
    }
  } else if (op == "window") {
    const int32_t delta = j.value("win", 0);
    if (delta > 0) {
      {
        std::lock_guard<std::mutex> wl(ch->window_mutex);
        ch->send_window =
            std::min<int32_t>(kChannelWindow, ch->send_window + delta);
      }
      ch->window_cv.notify_all();
    }
  } else if (op == "close") {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = channels_.find(key);
      if (it != channels_.end() && it->second == ch) channels_.erase(it);
    }
    ch->Close();
  }
  return true;
}

void PortForwardMux::DisconnectPeer(const std::string& peer_id) {
  // Stop listeners for this peer FIRST so accept threads cannot open new channels.
  std::vector<std::shared_ptr<Listener>> closing_listeners;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = listeners_.begin(); it != listeners_.end();) {
      if (it->second && it->second->peer_id == peer_id) {
        closing_listeners.push_back(std::move(it->second));
        it = listeners_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& l : closing_listeners) {
    if (l) l->Stop();
  }

  std::vector<std::shared_ptr<Channel>> closing_channels;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = channels_.begin(); it != channels_.end();) {
      if (it->second && it->second->peer_id == peer_id) {
        closing_channels.push_back(std::move(it->second));
        it = channels_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& c : closing_channels) {
    if (c) c->Close();
  }
}

void PortForwardMux::ShutdownAll() {
  shutting_down_.store(true, std::memory_order_release);
  // 1. Stop all listeners FIRST so accept threads finish before channels_ are drained.
  std::unordered_map<int, std::shared_ptr<Listener>> lns;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    send_cb_ = nullptr;
    lns.swap(listeners_);
  }
  for (auto& [_, l] : lns) {
    if (l) l->Stop();
  }
  // 2. Wait briefly for any in-flight async TCP connect workers to observe shutting_down_.
  for (int i = 0; i < 60 && active_connects_.load(std::memory_order_acquire) > 0;
       ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  // 3. Now swap and close all channels cleanly.
  std::unordered_map<std::string, std::shared_ptr<Channel>> chs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    chs.swap(channels_);
  }
  for (auto& [_, c] : chs) {
    if (c) c->Close();
  }
}

}  // namespace hagedesk
