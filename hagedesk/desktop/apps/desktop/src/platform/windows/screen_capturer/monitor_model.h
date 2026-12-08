/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-08
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_MONITOR_MODEL_H_
#define CROSSDESK_MONITOR_MODEL_H_

#include <Windows.h>

#include <algorithm>
#include <string>

#include "display_label.h"

namespace crossdesk {

// The monitor name descriptor (EDID tag 0xFC), e.g. "S27H85x". Empty when the
// monitor does not report one.
inline std::wstring EdidMonitorName(const unsigned char* edid, size_t size) {
  for (const size_t offset : {54, 72, 90, 108}) {
    if (size < offset + 18) break;
    const unsigned char* descriptor = edid + offset;
    if (descriptor[0] != 0 || descriptor[1] != 0 || descriptor[2] != 0 ||
        descriptor[3] != 0xFC) {
      continue;
    }
    std::wstring name;
    for (size_t index = 5; index < 18; ++index) {
      const unsigned char character = descriptor[index];
      if (character == '\0' || character == '\n' || character == '\r') break;
      name.push_back(static_cast<wchar_t>(character));
    }
    while (!name.empty() && (name.back() == L' ' || name.back() == L'\t'))
      name.pop_back();
    return name;
  }
  return {};
}

// Model of an attached display, taken from its EDID. Windows labels a monitor
// without its own INF "Generic PnP Monitor" (localized), which is no model at
// all, hence the EDID lookup. Empty when the monitor reports no name.
inline std::string QueryMonitorModel(HMONITOR monitor) {
  if (!monitor) return {};
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (!GetMonitorInfoW(monitor, &info)) return {};

  DISPLAY_DEVICEW device{};
  device.cb = sizeof(device);
  if (!EnumDisplayDevicesW(info.szDevice, 0, &device,
                          EDD_GET_DEVICE_INTERFACE_NAME) ||
      !device.DeviceID[0]) {
    return {};
  }
  // The interface path (it starts with a 4-character "\\?\" prefix) carries the
  // monitor's PnP instance as "DISPLAY#SAM0E0E#5&.." before "#{guid}". Without
  // that flag Windows reports an unrelated "MONITOR\..\{class guid}" id that
  // has no registry key.
  std::wstring instance(device.DeviceID);
  constexpr wchar_t kInterfacePrefix[] = L"\\\\?\\";
  constexpr size_t kPrefixLength = 4;
  const auto interface_class = instance.rfind(L"#{");
  if (instance.rfind(kInterfacePrefix, 0) != 0 ||
      interface_class == std::wstring::npos) {
    return {};
  }
  instance = instance.substr(kPrefixLength, interface_class - kPrefixLength);
  std::replace(instance.begin(), instance.end(), L'#', L'\\');

  std::wstring path = L"SYSTEM\\CurrentControlSet\\Enum\\";
  path += instance;
  path += L"\\Device Parameters";
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_QUERY_VALUE,
                    &key) != ERROR_SUCCESS) {
    return {};
  }
  unsigned char edid[512];
  DWORD size = sizeof(edid);
  DWORD type = 0;
  const LONG status =
      RegQueryValueExW(key, L"EDID", nullptr, &type, edid, &size);
  RegCloseKey(key);
  if (status != ERROR_SUCCESS || type != REG_BINARY) return {};
  return WideToUtf8(EdidMonitorName(edid, size));
}

}  // namespace crossdesk

#endif  // CROSSDESK_MONITOR_MODEL_H_
