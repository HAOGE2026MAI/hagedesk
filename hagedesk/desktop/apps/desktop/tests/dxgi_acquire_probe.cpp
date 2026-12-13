#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <string_view>
#include <thread>

namespace {
std::atomic<bool> running{true};
HWND trigger = nullptr;

void MotionThread() {
  WNDCLASSW wc{};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"HageDxgiAcquireProbe";
  RegisterClassW(&wc);
  trigger = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
      wc.lpszClassName, L"probe", WS_POPUP | WS_VISIBLE, 40, 40, 128, 128,
      nullptr, nullptr, wc.hInstance, nullptr);
  if (trigger) SetForegroundWindow(trigger);
  int tick = 0;
  while (running) {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (trigger) {
      HDC dc = GetDC(trigger);
      HBRUSH brush = CreateSolidBrush(RGB(tick++ % 255, 90, 180));
      RECT rect{0, 0, 128, 128};
      FillRect(dc, &rect, brush);
      DeleteObject(brush);
      ReleaseDC(trigger, dc);
      DwmFlush();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  if (trigger) DestroyWindow(trigger);
}
}  // namespace

int main(int argc, char** argv) {
  const bool present_mode = argc > 1 && std::string_view(argv[1]) == "--present";
  Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) return 2;
  Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
  Microsoft::WRL::ComPtr<IDXGIOutput> output;
  for (UINT a = 0; factory->EnumAdapters(a, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++a) {
    if (adapter->EnumOutputs(0, output.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND) break;
  }
  if (!adapter || !output) return 3;
  DXGI_ADAPTER_DESC desc{};
  adapter->GetDesc(&desc);
  std::printf("adapter=%ls\n", desc.Description);
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
  D3D_FEATURE_LEVEL level{};
  HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
      D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
      device.GetAddressOf(), &level, context.GetAddressOf());
  if (FAILED(hr)) { std::printf("device_hr=0x%08x\n", hr); return 4; }
  Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication;
  Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
  hr = output.As(&output1);
  if (FAILED(hr)) { std::printf("output1_hr=0x%08x\n", hr); return 5; }
  hr = output1->DuplicateOutput(device.Get(), duplication.GetAddressOf());
  if (FAILED(hr)) { std::printf("duplicate_hr=0x%08x\n", hr); return 5; }
  std::thread motion;
  Microsoft::WRL::ComPtr<IDXGISwapChain1> swapchain;
  if (present_mode) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HageDxgiPresentProbe";
    RegisterClassW(&wc);
    trigger = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"present",
        WS_POPUP | WS_VISIBLE, 40, 40, 128, 128, nullptr, nullptr,
        wc.hInstance, nullptr);
    Microsoft::WRL::ComPtr<IDXGIFactory2> factory2;
    factory.As(&factory2);
    DXGI_SWAP_CHAIN_DESC1 desc1{};
    desc1.Width = 128; desc1.Height = 128;
    desc1.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc1.SampleDesc.Count = 1;
    desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc1.BufferCount = 2;
    desc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    hr = factory2->CreateSwapChainForHwnd(device.Get(), trigger, &desc1,
                                         nullptr, nullptr, swapchain.GetAddressOf());
    if (FAILED(hr)) { std::printf("swapchain_hr=0x%08x\n", hr); return 6; }
  } else {
    motion = std::thread(MotionThread);
  }
  int success = 0;
  for (int i = 0; i < 16; ++i) {
    if (present_mode) {
      MSG msg{};
      while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
      if (swapchain) swapchain->Present(1, 0);
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    Microsoft::WRL::ComPtr<IDXGIResource> resource;
    hr = duplication->AcquireNextFrame(1000, &info, resource.GetAddressOf());
    std::printf("acquire=%d hr=0x%08x last_present=%lld mouse=%lld shape=%u resource=%d\n",
        i, static_cast<unsigned>(hr), info.LastPresentTime.QuadPart,
        info.LastMouseUpdateTime.QuadPart, info.PointerShapeBufferSize,
        resource ? 1 : 0);
    std::fflush(stdout);
    if (SUCCEEDED(hr)) {
      ++success;
      duplication->ReleaseFrame();
    }
  }
  running = false;
  if (motion.joinable()) motion.join();
  if (present_mode && trigger) DestroyWindow(trigger);
  duplication.Reset();
  device.Reset();
  std::printf("DXGI_PROBE success=%d\n", success);
  return success > 0 ? 0 : 1;
}
