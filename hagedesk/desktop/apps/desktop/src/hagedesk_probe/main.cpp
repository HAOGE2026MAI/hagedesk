// HageDeskProbe - Out-of-process GPU hardware codec & blacklist prober
// Isolates broken GPU drivers (DXGI/NVENC/HEVC) from the main HageDesk UI.

#include <nlohmann/json.hpp>

#include <cstdio>
#include <fstream>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <dxgi.h>
#pragma comment(lib, "dxgi.lib")
#endif

namespace {

using json = nlohmann::json;

#ifdef _WIN32
std::string WideToUtf8(const wchar_t* wstr) {
  if (!wstr || !*wstr) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 1) return {};
  std::string out(static_cast<size_t>(n - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), n, nullptr, nullptr);
  return out;
}
#endif

bool MatchesBlacklist(const std::string& gpu_name, const json& blacklist,
                      const char* section) {
  if (!blacklist.is_object() || !blacklist.contains(section) ||
      !blacklist[section].is_array()) {
    return false;
  }
  for (const auto& rule : blacklist[section]) {
    if (!rule.is_object() || !rule.contains("graphic_cards") ||
        !rule["graphic_cards"].is_array()) {
      continue;
    }
    for (const auto& pat : rule["graphic_cards"]) {
      if (!pat.is_string()) continue;
      try {
        std::regex re(pat.get<std::string>(), std::regex_constants::icase);
        if (std::regex_search(gpu_name, re)) return true;
      } catch (...) {
      }
    }
  }
  return false;
}

}  // namespace

int main(int argc, char** argv) {
  std::string out_path;
  std::string blacklist_path;
  for (int i = 1; i + 1 < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--out") out_path = argv[++i];
    else if (arg == "--blacklist") blacklist_path = argv[++i];
  }

  json blacklist = json::parse(R"({
    "version": 1,
    "disable_h265_decoder": [
      { "platforms": ["windows"], "graphic_cards": ["GTX\\s*[6-9]", "GT\\s*[6-9]", "NVIDIA\\s*QUADRO\\s*[KM]"] }
    ],
    "disable_av1_encoder": []
  })", nullptr, false);

  if (!blacklist_path.empty()) {
    std::ifstream bfs(blacklist_path);
    if (bfs) {
      std::stringstream ss;
      ss << bfs.rdbuf();
      auto parsed = json::parse(ss.str(), nullptr, false);
      if (parsed.is_object()) blacklist = std::move(parsed);
    }
  }

  json adapters = json::array();
  bool has_nvidia = false;
  bool has_intel = false;
  bool has_amd = false;
  bool allow_h265_decode = true;
  bool allow_av1_encode = true;
  std::string primary_gpu = "Software";
  std::string fingerprint;

#ifdef _WIN32
  IDXGIFactory1* factory = nullptr;
  if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                   reinterpret_cast<void**>(&factory))) &&
      factory) {
    IDXGIAdapter1* adapter = nullptr;
    for (UINT idx = 0; factory->EnumAdapters1(idx, &adapter) != DXGI_ERROR_NOT_FOUND;
         ++idx) {
      DXGI_ADAPTER_DESC1 desc{};
      if (SUCCEEDED(adapter->GetDesc1(&desc))) {
        const std::string name = WideToUtf8(desc.Description);
        const bool is_software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        adapters.push_back({
            {"index", idx},
            {"name", name},
            {"vendor_id", desc.VendorId},
            {"device_id", desc.DeviceId},
            {"vram_mb", static_cast<uint64_t>(desc.DedicatedVideoMemory / (1024ULL * 1024ULL))},
            {"software", is_software},
        });
        if (!is_software) {
          if (primary_gpu == "Software") primary_gpu = name;
          if (desc.VendorId == 0x10DE) has_nvidia = true;
          if (desc.VendorId == 0x8086) has_intel = true;
          if (desc.VendorId == 0x1002) has_amd = true;
          if (MatchesBlacklist(name, blacklist, "disable_h265_decoder")) {
            allow_h265_decode = false;
          }
          if (MatchesBlacklist(name, blacklist, "disable_av1_encoder")) {
            allow_av1_encode = false;
          }
          fingerprint += name + ":" + std::to_string(desc.DeviceId) + ";";
        }
      }
      adapter->Release();
    }
    factory->Release();
  }

  HMODULE nvenc = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr,
                                 LOAD_LIBRARY_SEARCH_SYSTEM32);
  const bool nvenc_dll_present = (nvenc != nullptr);
  if (nvenc) FreeLibrary(nvenc);
#else
  const bool nvenc_dll_present = false;
#endif

  const json result = {
      {"schema", 1},
      {"primary_gpu", primary_gpu},
      {"fingerprint", fingerprint},
      {"adapters", adapters},
      {"capabilities",
       {
           {"nvidia", has_nvidia},
           {"intel", has_intel},
           {"amd", has_amd},
           {"nvenc_runtime", nvenc_dll_present},
           {"allow_h265_decode", allow_h265_decode},
           {"allow_av1_encode", allow_av1_encode},
           {"recommended_codec", allow_h265_decode ? "h265" : "h264"},
       }},
  };

  const std::string output = result.dump(2);
  if (!out_path.empty()) {
    std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
    if (ofs) {
      ofs << output;
      return 0;
    }
    return 1;
  }
  std::cout << output << std::endl;
  return 0;
}
