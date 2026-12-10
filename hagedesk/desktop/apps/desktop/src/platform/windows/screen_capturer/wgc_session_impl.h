#ifndef _WGC_SESSION_IMPL_H_
#define _WGC_SESSION_IMPL_H_

#include <d3d11_4.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>

#include "wgc_session.h"

namespace crossdesk {

class HdrToneMapper;

class WgcSessionImpl : public WgcSession {
  struct __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1"))
  IDirect3DDxgiInterfaceAccess : ::IUnknown {
    virtual HRESULT __stdcall GetInterface(GUID const& id, void** object) = 0;
  };

  template <typename T>
  inline auto GetDXGIInterfaceFromObject(
      winrt::Windows::Foundation::IInspectable const& object) {
    auto access = object.as<IDirect3DDxgiInterfaceAccess>();
    winrt::com_ptr<T> result;
    winrt::check_hresult(
        access->GetInterface(winrt::guid_of<T>(), result.put_void()));
    return result;
  }

  struct {
    union {
      HWND hwnd;
      HMONITOR hmonitor;
    };
    bool is_window;
  } target_{0};

 public:
  WgcSessionImpl(int id);
  ~WgcSessionImpl() override;

 public:
  void Release() override;

  int Initialize(HWND hwnd) override;
  int Initialize(HMONITOR hmonitor) override;

  void RegisterObserver(wgc_session_observer* observer) override;

  int Start(bool show_cursor) override;
  int Stop() override;

  int Pause() override;
  int Resume() override;
  std::chrono::steady_clock::time_point Sample(int fps,
                                               bool pointer_changed) override;

 private:
  auto CreateD3D11Device();
  auto CreateCaptureItemForWindow(HWND hwnd);
  auto CreateCaptureItemForMonitor(HMONITOR hmonitor);

  HRESULT CreateMappedTexture(ID3D11Texture2D* source);
  winrt::Windows::Graphics::DirectX::DirectXPixelFormat CapturePixelFormat() const;
  void OnFrame(
      winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool const&
          sender,
      winrt::Windows::Foundation::IInspectable const& args);
  void OnClosed(winrt::Windows::Graphics::Capture::GraphicsCaptureItem const&,
                winrt::Windows::Foundation::IInspectable const&);
  void ReadFrameLocked(const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame);

  struct DetachedCaptureResources {
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame pending_frame{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::FrameArrived_revoker
        frame_trigger;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem::Closed_revoker
        close_trigger;
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool framepool{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};

    void CloseUnlocked() noexcept;
  };

  int InitializeLocked();
  void ReportFrameFailureLocked(HRESULT error, wgc_session_observer*& notify_observer);
  int StartLocked(std::unique_lock<std::mutex>& locker, bool show_cursor);
  int StartCaptureLocked(bool show_cursor);
  DetachedCaptureResources DetachStopResourcesLocked();
  DetachedCaptureResources DetachCleanUpResourcesLocked();
  void CleanUp();

  // void message_func();

 private:
  int id_ = -1;
  std::mutex lock_;
  // Strict leaf mutex protecting only pending_frame_ and pending_frame_error_.
  // Never call WinRT, D3D11, or observer callbacks while holding frame_lock_,
  // and never acquire lock_ from WinRT FrameArrived/Closed callbacks.
  std::mutex frame_lock_;
  bool is_initialized_ = false;
  bool is_running_ = false;
  bool is_paused_ = false;
  bool stop_requested_ = false;
  bool restart_on_sample_ = false;
  std::atomic<bool> accepting_frames_{false};
  std::atomic<bool> paused_atomic_{false};
  std::atomic<bool> reinit_on_sample_{false};
  bool last_show_cursor_ = false;
  bool frame_failure_reported_ = false;
  bool has_pending_frame_error_ = false;
  HRESULT pending_frame_error_ = S_OK;
  int applied_fps_ = 0;
  int settle_refreshes_remaining_ = 0;
  std::chrono::steady_clock::time_point repeat_after_{};
  std::chrono::steady_clock::time_point next_hdr_check_{};
  float hdr_white_scale_ = 0;
  std::unique_ptr<HdrToneMapper> hdr_tone_mapper_;
  winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame pending_frame_{nullptr};

  wgc_session_observer* observer_ = nullptr;
  std::atomic<wgc_session_observer*> observer_atomic_{nullptr};

  // wgc
  winrt::Windows::Graphics::Capture::GraphicsCaptureItem capture_item_{nullptr};
  winrt::Windows::Graphics::Capture::GraphicsCaptureSession capture_session_{
      nullptr};
  winrt::Windows::Graphics::SizeInt32 capture_frame_size_;

  winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice
      d3d11_direct_device_{nullptr};
  winrt::com_ptr<ID3D11DeviceContext> d3d11_device_context_{nullptr};
  winrt::com_ptr<ID3D11Texture2D> d3d11_texture_mapped_{nullptr};

  winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool
      capture_framepool_{nullptr};
  winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::
      FrameArrived_revoker capture_framepool_trigger_;
  winrt::Windows::Graphics::Capture::GraphicsCaptureItem::Closed_revoker
      capture_close_trigger_;
};

// template <typename T>
// inline auto WgcSessionImpl::GetDXGIInterfaceFromObject(
//     winrt::Windows::Foundation::IInspectable const &object) {
//   auto access = object.as<IDirect3DDxgiInterfaceAccess>();
//   winrt::com_ptr<T> result;
//   winrt::check_hresult(
//       access->GetInterface(winrt::guid_of<T>(), result.put_void()));
//   return result;
// }
}  // namespace crossdesk
#endif
