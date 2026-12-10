#include "terminal_service.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#endif

#include "rd_log.h"

namespace hagedesk {
using crossdesk::get_logger;

using json = nlohmann::json;

std::string Base64EncodeBytes(const uint8_t* data, size_t len) {
  if (!data || len == 0) return {};
  const size_t out_len = 4 * ((len + 2) / 3);
  std::string out(out_len, '\0');
  const int written = EVP_EncodeBlock(
      reinterpret_cast<unsigned char*>(out.data()), data, static_cast<int>(len));
  if (written < 0) return {};
  out.resize(static_cast<size_t>(written));
  return out;
}

std::vector<uint8_t> Base64DecodeBytes(const std::string& b64) {
  if (b64.empty()) return {};
  std::vector<uint8_t> out((b64.size() / 4) * 3 + 3);
  const int decoded = EVP_DecodeBlock(
      out.data(), reinterpret_cast<const unsigned char*>(b64.data()),
      static_cast<int>(b64.size()));
  if (decoded < 0) return {};
  size_t pad = 0;
  if (!b64.empty() && b64.back() == '=') ++pad;
  if (b64.size() >= 2 && b64[b64.size() - 2] == '=') ++pad;
  if (static_cast<size_t>(decoded) < pad) return {};
  out.resize(static_cast<size_t>(decoded) - pad);
  return out;
}

struct TerminalService::Session {
  std::string id;
  std::string owner_remote_id;
  std::string attached_remote_id;
  std::mutex io_mutex;
  std::mutex join_mutex;
  std::deque<char> replay_buf;
  std::atomic<bool> running{false};
  std::atomic<bool> stopping{false};
  std::thread reader_thread;
#ifdef _WIN32
  HPCON hpc = nullptr;
  HANDLE h_pipe_in_write = INVALID_HANDLE_VALUE;
  HANDLE h_pipe_out_read = INVALID_HANDLE_VALUE;
  HANDLE h_process = nullptr;
  HANDLE h_job = nullptr;
#endif

  ~Session() { Stop(); }

  void AppendReplayLocked(const char* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
      replay_buf.push_back(data[i]);
    }
    while (replay_buf.size() > kReplayBufferBytes) {
      replay_buf.pop_front();
    }
  }

  void Stop() {
    running.store(false, std::memory_order_release);
    if (!stopping.exchange(true, std::memory_order_acq_rel)) {
#ifdef _WIN32
      HPCON local_hpc = nullptr;
      HANDLE local_job = nullptr;
      HANDLE local_in = INVALID_HANDLE_VALUE;
      HANDLE local_out = INVALID_HANDLE_VALUE;
      HANDLE local_proc = nullptr;
      {
        std::lock_guard<std::mutex> lock(io_mutex);
        local_hpc = std::exchange(hpc, nullptr);
        local_job = std::exchange(h_job, nullptr);
        local_in = std::exchange(h_pipe_in_write, INVALID_HANDLE_VALUE);
        local_out = std::exchange(h_pipe_out_read, INVALID_HANDLE_VALUE);
        local_proc = std::exchange(h_process, nullptr);
      }
      // Close pseudo console first so the attached shell receives EOF/exit cleanly,
      // then close the Job Object (KILL_ON_JOB_CLOSE) to terminate any child tree,
      // then unblock/close pipes outside io_mutex.
      if (local_hpc != nullptr) {
        ClosePseudoConsole(local_hpc);
      }
      if (local_job != nullptr) {
        CloseHandle(local_job);
      }
      if (local_in != INVALID_HANDLE_VALUE) {
        CloseHandle(local_in);
      }
      if (local_out != INVALID_HANDLE_VALUE) {
        CancelIoEx(local_out, nullptr);
        CloseHandle(local_out);
      }
      if (local_proc != nullptr) {
        TerminateProcess(local_proc, 0);
        CloseHandle(local_proc);
      }
#endif
    }
    std::lock_guard<std::mutex> jlock(join_mutex);
    if (reader_thread.joinable()) {
      if (reader_thread.get_id() != std::this_thread::get_id()) {
        reader_thread.join();
      } else {
        reader_thread.detach();
      }
    }
  }
};

TerminalService::TerminalService() = default;
TerminalService::~TerminalService() { ShutdownAll(); }

void TerminalService::SetSendCallback(SendFrameCallback cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  send_cb_ = std::move(cb);
}

void TerminalService::EmitFrame(const std::string& remote_id,
                                const std::string& op,
                                const std::string& session_id,
                                const std::string& data_b64, int exit_code,
                                const std::string& error_text) {
  SendFrameCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    cb = send_cb_;
  }
  if (!cb || remote_id.empty()) return;
  json msg = {{"type", "hage_terminal"},
              {"op", op},
              {"session_id", session_id}};
  if (!data_b64.empty()) msg["data_b64"] = data_b64;
  if (!error_text.empty()) msg["error"] = error_text;
  if (op == "exit") msg["exit_code"] = exit_code;
  cb(remote_id, msg.dump());
}

void TerminalService::ReapStoppedSessions() {
  std::vector<std::shared_ptr<Session>> dead;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = sessions_.begin(); it != sessions_.end();) {
      if (!it->second || !it->second->running.load(std::memory_order_acquire)) {
        dead.push_back(std::move(it->second));
        it = sessions_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& s : dead) {
    if (s) s->Stop();
  }
}

std::shared_ptr<TerminalService::Session> TerminalService::CreateSession(
    const std::string& session_id, const std::string& owner_remote_id, int cols,
    int rows, const std::string& shell_override) {
#ifdef _WIN32
  HANDLE in_read = INVALID_HANDLE_VALUE;
  HANDLE in_write = INVALID_HANDLE_VALUE;
  HANDLE out_read = INVALID_HANDLE_VALUE;
  HANDLE out_write = INVALID_HANDLE_VALUE;
  if (!CreatePipe(&in_read, &in_write, nullptr, 0) ||
      !CreatePipe(&out_read, &out_write, nullptr, 0)) {
    if (in_read != INVALID_HANDLE_VALUE) CloseHandle(in_read);
    if (in_write != INVALID_HANDLE_VALUE) CloseHandle(in_write);
    if (out_read != INVALID_HANDLE_VALUE) CloseHandle(out_read);
    if (out_write != INVALID_HANDLE_VALUE) CloseHandle(out_write);
    return nullptr;
  }

  COORD size{};
  size.X = static_cast<SHORT>(std::clamp(cols, 20, 400));
  size.Y = static_cast<SHORT>(std::clamp(rows, 5, 200));
  HPCON hpc = nullptr;
  if (FAILED(CreatePseudoConsole(size, in_read, out_write, 0, &hpc))) {
    CloseHandle(in_read);
    CloseHandle(in_write);
    CloseHandle(out_read);
    CloseHandle(out_write);
    return nullptr;
  }
  CloseHandle(in_read);
  CloseHandle(out_write);

  SIZE_T attr_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<uint8_t> attr_buf(attr_size);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(STARTUPINFOEXW);
  // Explicitly clear inherited std handles so the child attaches strictly to
  // the ConPTY pseudo console even when the host process itself has redirected
  // stdout/stderr pipes (e.g. service/updater/test harness).
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = nullptr;
  si.StartupInfo.hStdOutput = nullptr;
  si.StartupInfo.hStdError = nullptr;
  si.lpAttributeList =
      reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
  if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size) ||
      !UpdateProcThreadAttribute(si.lpAttributeList, 0,
                                 PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc,
                                 sizeof(hpc), nullptr, nullptr)) {
    DeleteProcThreadAttributeList(si.lpAttributeList);
    ClosePseudoConsole(hpc);
    CloseHandle(in_write);
    CloseHandle(out_read);
    return nullptr;
  }

  // Create Job Object with KILL_ON_JOB_CLOSE so closing the session cleans up
  // the entire spawned child process tree.
  HANDLE h_job = CreateJobObjectW(nullptr, nullptr);
  if (h_job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(h_job, JobObjectExtendedLimitInformation, &jeli,
                            sizeof(jeli));
  }

  std::wstring cmdline = L"cmd.exe";
  if (shell_override == "powershell") {
    cmdline = L"powershell.exe -NoLogo";
  }
  std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
  cmd_buf.push_back(L'\0');

  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(
      nullptr, cmd_buf.data(), nullptr, nullptr, FALSE,
      EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, nullptr, nullptr,
      &si.StartupInfo, &pi);
  DeleteProcThreadAttributeList(si.lpAttributeList);
  if (!ok) {
    if (h_job != nullptr) CloseHandle(h_job);
    ClosePseudoConsole(hpc);
    CloseHandle(in_write);
    CloseHandle(out_read);
    LOG_WARN("TerminalService: CreateProcessW failed err={}", GetLastError());
    return nullptr;
  }
  if (h_job != nullptr) {
    AssignProcessToJobObject(h_job, pi.hProcess);
  }
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);

  auto sess = std::make_shared<Session>();
  sess->id = session_id;
  sess->owner_remote_id = owner_remote_id;
  sess->attached_remote_id = owner_remote_id;
  sess->hpc = hpc;
  sess->h_pipe_in_write = in_write;
  sess->h_pipe_out_read = out_read;
  sess->h_process = pi.hProcess;
  sess->h_job = h_job;
  sess->running.store(true, std::memory_order_release);

  std::weak_ptr<Session> weak_sess = sess;
  sess->reader_thread = std::thread([this, weak_sess]() {
    char buf[4096];
    for (;;) {
      auto s = weak_sess.lock();
      if (!s || !s->running.load(std::memory_order_acquire)) break;
      HANDLE read_handle = INVALID_HANDLE_VALUE;
      {
        std::lock_guard<std::mutex> lock(s->io_mutex);
        read_handle = s->h_pipe_out_read;
      }
      if (read_handle == INVALID_HANDLE_VALUE) break;
      DWORD read_bytes = 0;
      const BOOL got =
          ReadFile(read_handle, buf, sizeof(buf), &read_bytes, nullptr);
      if (!got || read_bytes == 0) {
        DWORD code = 0;
        std::string target;
        {
          std::lock_guard<std::mutex> lock(s->io_mutex);
          if (s->h_process) GetExitCodeProcess(s->h_process, &code);
          target = s->attached_remote_id;
        }
        s->running.store(false, std::memory_order_release);
        EmitFrame(target, "exit", s->id, "", static_cast<int>(code));
        break;
      }
      std::string target;
      {
        std::lock_guard<std::mutex> lock(s->io_mutex);
        s->AppendReplayLocked(buf, read_bytes);
        target = s->attached_remote_id;
      }
      EmitFrame(target, "output", s->id,
                Base64EncodeBytes(reinterpret_cast<const uint8_t*>(buf),
                                  read_bytes));
    }
  });
  return sess;
#else
  (void)session_id;
  (void)owner_remote_id;
  (void)cols;
  (void)rows;
  (void)shell_override;
  return nullptr;
#endif
}

bool TerminalService::HandleHostMessage(const std::string& remote_id,
                                        const std::string& json_payload) {
  const auto j = json::parse(json_payload, nullptr, false);
  if (!j.is_object() || j.value("type", std::string()) != "hage_terminal") {
    return false;
  }
  const std::string op = j.value("op", std::string());
  const std::string raw_sid = j.value("session_id", std::string("default"));
  if (raw_sid.empty() || raw_sid.size() > 128) return true;
  // Scope session keys per controller so one peer cannot access another peer's shell.
  const std::string key = remote_id + "#" + raw_sid;

  if (op == "open") {
    ReapStoppedSessions();
    const int cols = j.value("cols", 100);
    const int rows = j.value("rows", 30);
    const std::string shell = j.value("shell", std::string("cmd"));
    std::shared_ptr<Session> existing;
    bool limit_reached = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = sessions_.find(key);
      if (it != sessions_.end() && it->second &&
          it->second->running.load(std::memory_order_acquire)) {
        existing = it->second;
      } else if (sessions_.size() >= kMaxSessions) {
        limit_reached = true;
      }
    }
    if (limit_reached) {
      EmitFrame(remote_id, "error", raw_sid, "", 0,
                "max terminal sessions (100) reached");
      return true;
    }
    if (existing) {
      std::string replay;
      {
        std::lock_guard<std::mutex> lock(existing->io_mutex);
        existing->attached_remote_id = remote_id;
        replay.assign(existing->replay_buf.begin(), existing->replay_buf.end());
      }
      EmitFrame(remote_id, "opened", raw_sid,
                Base64EncodeBytes(reinterpret_cast<const uint8_t*>(replay.data()),
                                  replay.size()));
      return true;
    }
    auto created = CreateSession(raw_sid, remote_id, cols, rows, shell);
    if (!created) {
      EmitFrame(remote_id, "error", raw_sid, "", 0, "ConPTY spawn failed");
      return true;
    }
    std::shared_ptr<Session> replaced;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = sessions_.find(key);
      if (it != sessions_.end()) replaced = std::move(it->second);
      sessions_[key] = created;
    }
    if (replaced) replaced->Stop();
    EmitFrame(remote_id, "opened", raw_sid, "");
    return true;
  }

  if (op == "close") {
    std::shared_ptr<Session> closing;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = sessions_.find(key);
      if (it != sessions_.end()) {
        closing = std::move(it->second);
        sessions_.erase(it);
      }
    }
    if (closing) closing->Stop();
    return true;
  }

  std::shared_ptr<Session> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(key);
    if (it != sessions_.end()) sess = it->second;
  }
  if (!sess) return true;

  if (op == "input") {
    std::string b64 = j.value("data_b64", std::string());
    if (b64.empty()) b64 = j.value("data", std::string());
    const auto bytes = Base64DecodeBytes(b64);
    if (!bytes.empty()) {
#ifdef _WIN32
      std::lock_guard<std::mutex> lock(sess->io_mutex);
      if (sess->h_pipe_in_write != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(sess->h_pipe_in_write, bytes.data(),
                  static_cast<DWORD>(bytes.size()), &written, nullptr);
      }
#endif
    }
  } else if (op == "resize") {
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(sess->io_mutex);
    if (sess->hpc != nullptr) {
      COORD sz{};
      sz.X = static_cast<SHORT>(std::clamp(j.value("cols", 100), 20, 400));
      sz.Y = static_cast<SHORT>(std::clamp(j.value("rows", 30), 5, 200));
      ResizePseudoConsole(sess->hpc, sz);
    }
#endif
  }
  return true;
}

void TerminalService::DetachController(const std::string& remote_id) {
  std::vector<std::shared_ptr<Session>> closing;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = sessions_.begin(); it != sessions_.end();) {
      if (it->second && it->second->owner_remote_id == remote_id) {
        closing.push_back(std::move(it->second));
        it = sessions_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& sess : closing) {
    if (sess) sess->Stop();
  }
}

void TerminalService::ShutdownAll() {
  std::unordered_map<std::string, std::shared_ptr<Session>> all;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    all.swap(sessions_);
  }
  for (auto& [_, sess] : all) {
    if (sess) sess->Stop();
  }
}

}  // namespace hagedesk
