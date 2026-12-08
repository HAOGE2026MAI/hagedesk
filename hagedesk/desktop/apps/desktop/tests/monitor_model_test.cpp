// Checks the EDID monitor-name decoder and, on a live desktop, the model
// reported for each attached display.
#include <Windows.h>

#include <iostream>
#include <string>
#include <vector>

#include "monitor_model.h"

namespace {

int failures = 0;

void Expect(bool condition, const char* message) {
  if (!condition) {
    ++failures;
    std::cerr << "FAIL: " << message << '\n';
  }
}

std::vector<unsigned char> EdidWithDescriptor(size_t offset,
                                             const std::string& text,
                                             char padding) {
  std::vector<unsigned char> edid(128, 0);
  // A timing descriptor in the first slot: it must not read as a name.
  edid[54] = edid[55] = edid[56] = 0x02;
  edid[57] = 0x3A;
  edid[offset] = edid[offset + 1] = edid[offset + 2] = 0;
  edid[offset + 3] = 0xFC;
  std::string field = text;
  field.resize(13, padding);
  std::memcpy(edid.data() + offset + 5, field.data(), 13);
  return edid;
}

BOOL WINAPI ListMonitor(HMONITOR monitor, HDC, LPRECT, LPARAM) {
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (GetMonitorInfoW(monitor, &info)) {
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD index = 0; EnumDisplayDevicesW(info.szDevice, index, &device, 0); ++index) {
      std::cout << "  monitor device " << index << ": "
                << crossdesk::WideToUtf8(device.DeviceID) << " | "
                << crossdesk::WideToUtf8(device.DeviceString) << '\n';
    }
    std::cout << "display " << crossdesk::WideToUtf8(info.szDevice) << " -> model ["
              << crossdesk::QueryMonitorModel(monitor) << "]\n";
  }
  return TRUE;
}

}  // namespace

int main() {
  using crossdesk::EdidMonitorName;

  auto edid = EdidWithDescriptor(54, "S27H85x", '\n');
  Expect(EdidMonitorName(edid.data(), edid.size()) == L"S27H85x",
         "the first name descriptor must be decoded");
  edid = EdidWithDescriptor(108, "P6", ' ');
  Expect(EdidMonitorName(edid.data(), edid.size()) == L"P6",
         "the last name descriptor must be decoded and trimmed");
  edid.assign(128, 0);
  edid[54] = edid[55] = edid[56] = 0;
  edid[57] = 0x10;  // A chromaticity block, not a name.
  Expect(EdidMonitorName(edid.data(), edid.size()).empty(),
         "a display without a name descriptor has no model");
  Expect(EdidMonitorName(EdidWithDescriptor(108, "P6", ' ').data(), 100).empty(),
         "a truncated EDID has no model");

  std::cout << "attached displays:\n";
  EnumDisplayMonitors(nullptr, nullptr, ListMonitor, 0);

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  std::cout << "monitor_model_test ok\n";
  return 0;
}
