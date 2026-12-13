#include "media/video/decode/nvcodec/nvidia_video_decoder.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

struct AccessUnit {
  std::vector<uint8_t> bytes;
  bool idr = false;
};

std::vector<AccessUnit> ParseAnnexB(const std::vector<uint8_t>& data) {
  struct Nal { size_t prefix = 0, begin = 0, end = 0; };
  std::vector<Nal> nals;
  for (size_t i = 0; i + 3 < data.size(); ++i) {
    size_t prefix = 0;
    if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) prefix = 3;
    else if (i + 4 < data.size() && data[i] == 0 && data[i + 1] == 0 &&
             data[i + 2] == 0 && data[i + 3] == 1) prefix = 4;
    if (!prefix) continue;
    const size_t begin = i + prefix;
    if (begin >= data.size()) break;
    if (!nals.empty()) nals.back().end = i;
    nals.push_back({i, begin, data.size()});
    i = begin;
  }
  std::vector<AccessUnit> units;
  size_t start = 0;
  bool has_vcl = false;
  for (const auto& nal : nals) {
    if (nal.end <= nal.begin || nal.begin + 2 >= data.size()) continue;
    const int type = (data[nal.begin] >> 1) & 0x3f;
    const bool vcl = type < 32;
    const bool first = vcl && (data[nal.begin + 2] & 0x80) != 0;
    if (first && has_vcl) {
      AccessUnit unit;
      unit.bytes.assign(data.begin() + start, data.begin() + nal.prefix);
      for (size_t i = start; i < nal.prefix && i + 3 < data.size(); ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
          const int nal_type = (data[i + 3] >> 1) & 0x3f;
          if (nal_type == 19 || nal_type == 20) unit.idr = true;
        }
      }
      if (!unit.bytes.empty()) units.push_back(std::move(unit));
      start = nal.prefix;
      has_vcl = false;
    }
    if (vcl) has_vcl = true;
  }
  if (start < data.size()) {
    AccessUnit unit;
    unit.bytes.assign(data.begin() + start, data.end());
    for (size_t i = start; i + 3 < data.size(); ++i) {
      if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
        const int nal_type = (data[i + 3] >> 1) & 0x3f;
        if (nal_type == 19 || nal_type == 20) unit.idr = true;
      }
    }
    if (!unit.bytes.empty()) units.push_back(std::move(unit));
  }
  return units;
}

struct Output {
  int64_t capture_us = 0;
  int width = 0;
  int height = 0;
  std::vector<uint8_t> nv12;
};

struct RunResult {
  std::vector<int> decode_results;
  std::vector<Output> frames;
};

RunResult Decode(const std::vector<AccessUnit>& units, bool native = false) {
  RunResult result;
  auto clock = std::make_shared<minirtc::SystemClock>();
  minirtc::NvidiaVideoDecoder decoder(clock, native, minirtc::VideoCodecType::H265);
  if (decoder.Init() != 0) throw std::runtime_error("NVDEC initialization failed");
  int64_t timestamp = 1;
  for (const auto& unit : units) {
    auto input = std::make_unique<minirtc::ReceivedFrame>(unit.bytes.data(), unit.bytes.size());
    input->SetCapturedTimestamp(timestamp);
    input->SetReceivedTimestamp(timestamp);
    ++timestamp;
    const int rc = decoder.Decode(std::move(input), [&](const minirtc::DecodedFrame* frame) {
      if (!frame) return;
      Output output;
      output.capture_us = frame->CapturedTimestamp();
      output.width = static_cast<int>(frame->DecodedWidth());
      output.height = static_cast<int>(frame->DecodedHeight());
      if (frame->Buffer() && frame->Size()) {
        output.nv12.assign(frame->Buffer(), frame->Buffer() + frame->Size());
      } else if (frame->NativeFrame() && frame->NativeFrame()->copy_to_nv12) {
        output.nv12.resize(static_cast<size_t>(output.width) * output.height * 3 / 2);
        if (frame->NativeFrame()->copy_to_nv12(frame->NativeFrame()->owner,
                                               output.nv12.data(), output.nv12.size()) != 0)
          output.nv12.clear();
      }
      result.frames.push_back(std::move(output));
    });
    result.decode_results.push_back(rc);
  }
  return result;
}

std::vector<uint8_t> Read(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) return {};
  const auto size = file.tellg();
  std::vector<uint8_t> bytes(static_cast<size_t>(size));
  file.seekg(0);
  file.read(reinterpret_cast<char*>(bytes.data()), size);
  return bytes;
}

void Write(const std::filesystem::path& path, const Output& output) {
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  file.write(reinterpret_cast<const char*>(output.nv12.data()), output.nv12.size());
}

struct RecoveryEvent {
  int index = 0;
  int bad_result = 0;
  int clean_result = 0;
  int bad_frames = 0;
  int clean_frames = 0;
  int64_t recovery_us = 0;
};

std::vector<RecoveryEvent> RunNativeRecoveryEvents(
    const std::vector<AccessUnit>& clean, const std::vector<AccessUnit>& damaged,
    const std::filesystem::path& out) {
  auto clock = std::make_shared<minirtc::SystemClock>();
  minirtc::NvidiaVideoDecoder decoder(clock, true, minirtc::VideoCodecType::H265);
  if (decoder.Init() != 0) throw std::runtime_error("NVDEC recovery initialization failed");
  auto feed = [&decoder](const AccessUnit& unit, int64_t timestamp,
                         const auto& callback) {
    auto input = std::make_unique<minirtc::ReceivedFrame>(unit.bytes.data(), unit.bytes.size());
    input->SetCapturedTimestamp(timestamp);
    input->SetReceivedTimestamp(timestamp);
    return decoder.Decode(std::move(input), callback);
  };
  int initialized_frames = 0;
  const auto count_initialized = [&initialized_frames](const minirtc::DecodedFrame*) {
    ++initialized_frames;
  };
  if (feed(clean[0], 1, count_initialized) != 0 ||
      feed(clean[1], 2, count_initialized) != 0 || initialized_frames == 0) {
    throw std::runtime_error("NVDEC recovery clean initialization failed");
  }

  std::vector<RecoveryEvent> events;
  std::ofstream jsonl(out / "recovery-events.jsonl", std::ios::binary | std::ios::trunc);
  for (int index = 0; index < 30; ++index) {
    const int64_t bad_timestamp = 1000 + index * 10;
    RecoveryEvent event;
    event.index = index;
    const auto started = std::chrono::steady_clock::now();
    const auto bad_callback = [&event, bad_timestamp](const minirtc::DecodedFrame* frame) {
      if (frame && frame->CapturedTimestamp() == bad_timestamp) ++event.bad_frames;
    };
    event.bad_result = feed(damaged[1], bad_timestamp, bad_callback);
    const auto clean_callback = [&event, started, bad_timestamp](const minirtc::DecodedFrame* frame) {
      if (!frame || frame->CapturedTimestamp() != bad_timestamp + 1) return;
      ++event.clean_frames;
      if (event.clean_frames == 1) {
        event.recovery_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count();
      }
    };
    event.clean_result = feed(clean[0], bad_timestamp + 1, clean_callback);
    const int advance_result = feed(clean[1], bad_timestamp + 2,
                                    [](const minirtc::DecodedFrame*) {});
    if (event.clean_result == 0 && advance_result != 0) event.clean_result = advance_result;
    events.push_back(event);
    const auto& saved = events.back();
    jsonl << "{\"index\":" << saved.index
          << ",\"bad_result\":" << saved.bad_result
          << ",\"clean_result\":" << saved.clean_result
          << ",\"bad_frames\":" << saved.bad_frames
          << ",\"clean_frames\":" << saved.clean_frames
          << ",\"recovery_us\":" << saved.recovery_us << "}\n";
  }
  return events;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::cerr << "usage: nvdec_corruption_test <received.h264> <out-dir>\n";
    return 2;
  }
  try {
    const auto input = Read(argv[1]);
    auto units = ParseAnnexB(input);
    size_t idr = units.size();
    for (size_t i = 0; i < units.size(); ++i) {
      if (units[i].idr) { idr = i; break; }
    }
    if (idr == units.size() || idr + 2 >= units.size()) {
      std::cerr << "Need an IDR and at least two subsequent access units, got " << units.size() << "\n";
      return 3;
    }
    std::vector<AccessUnit> sample{units[idr], units[idr + 1], units[idr + 2]};
    auto damaged = sample;
    auto& slice = damaged[1].bytes;
    if (slice.size() < 64) {
      std::cerr << "Damaged access unit is too small for a payload-only mutation\n";
      return 3;
    }
    // Preserve Annex-B prefixes and NAL headers; alter only slice payload bytes.
    for (size_t offset = 32; offset < slice.size(); offset += 251)
      slice[offset] ^= 0x35;
    const auto clean = Decode(sample);
    const auto corrupt = Decode(damaged);
    AccessUnit combined;
    combined.bytes = sample[0].bytes;
    combined.bytes.insert(combined.bytes.end(), damaged[1].bytes.begin(), damaged[1].bytes.end());
    combined.idr = true;
    const auto multi = Decode(std::vector<AccessUnit>{combined});
    const bool multi_valid_delivered = !multi.frames.empty();
    const bool multi_error_returned = !multi.decode_results.empty() && multi.decode_results[0] < 0;
    const bool multi_covered = multi_valid_delivered && multi_error_returned;
    if (multi_valid_delivered && !multi_error_returned) {
      std::cerr << "NVDEC_MULTI_AU_ERROR_NOT_REPORTED\n";
      return 5;
    }
    auto damaged_idr = sample;
    for (size_t offset = 32; offset < damaged_idr[0].bytes.size(); offset += 251)
      damaged_idr[0].bytes[offset] ^= 0x35;
    const auto bad_idr = Decode(std::vector<AccessUnit>{damaged_idr[0], sample[1], sample[0], sample[1]});
    const bool bad_idr_rejected = !bad_idr.decode_results.empty() && bad_idr.decode_results[0] < 0;
    const bool bad_idr_delivered = std::any_of(bad_idr.frames.begin(), bad_idr.frames.end(),
        [](const Output& frame) { return frame.capture_us == 1; });
    const bool recovered_after_bad_idr = std::any_of(bad_idr.frames.begin(), bad_idr.frames.end(),
        [](const Output& frame) { return frame.capture_us >= 3; });
    if (!bad_idr_rejected || bad_idr_delivered || !recovered_after_bad_idr) {
      std::cerr << "NVDEC_BAD_IDR_OR_RECOVERY_FAILED\n";
      return 5;
    }
    const auto native_clean = Decode(sample, true);
    const auto native_corrupt = Decode(damaged, true);
    const bool native_rejected = native_corrupt.decode_results.size() > 1 && native_corrupt.decode_results[1] < 0;
    const bool native_delivered = std::any_of(native_corrupt.frames.begin(), native_corrupt.frames.end(),
        [](const Output& frame) { return frame.capture_us == 2; });
    if (native_clean.frames.size() != 3 || !native_rejected || native_delivered) {
      std::cerr << "NVDEC_NATIVE_PATH_FAILED\n";
      return 5;
    }
    const auto out = std::filesystem::path(argv[2]);
    std::filesystem::create_directories(out);
    const auto recovery = RunNativeRecoveryEvents(sample, damaged, out);
    std::vector<int64_t> recovery_times;
    int recovery_failures = 0;
    for (const auto& event : recovery) {
      if (event.bad_result >= 0 || event.bad_frames != 0 ||
          event.clean_result != 0 || event.clean_frames != 1 ||
          event.recovery_us <= 0) {
        ++recovery_failures;
      }
      recovery_times.push_back(event.recovery_us);
    }
    std::sort(recovery_times.begin(), recovery_times.end());
    const auto percentile = [&recovery_times](double fraction) {
      if (recovery_times.empty()) return int64_t{0};
      const size_t index = std::min(recovery_times.size() - 1,
          static_cast<size_t>(std::ceil(recovery_times.size() * fraction) - 1));
      return recovery_times[index];
    };
    double max_mae = 0;
    size_t mismatching_frames = 0;
    bool damaged_frame_rejected = corrupt.decode_results[1] < 0;
    bool damaged_frame_delivered = false;
    for (const auto& b : corrupt.frames) {
      if (b.capture_us == 2) damaged_frame_delivered = true;
    }
    for (size_t i = 0; i < std::min(clean.frames.size(), corrupt.frames.size()); ++i) {
      const auto& a = clean.frames[i];
      const auto& b = corrupt.frames[i];
      if (a.capture_us != b.capture_us) continue;
      if (a.nv12.size() != b.nv12.size() || a.nv12.empty()) continue;
      double error = 0;
      size_t changed = 0;
      for (size_t p = 0; p < a.nv12.size(); ++p) {
        const int d = std::abs(int(a.nv12[p]) - int(b.nv12[p]));
        error += d;
        if (d > 30) ++changed;
      }
      const double mae = error / a.nv12.size();
      max_mae = std::max(max_mae, mae);
      if (mae > 5 || changed > a.nv12.size() / 100) {
        ++mismatching_frames;
        Write(out / ("clean_" + std::to_string(i) + ".nv12"), a);
        Write(out / ("corrupt_" + std::to_string(i) + ".nv12"), b);
      }
    }
    std::ofstream report(out / "report.json", std::ios::binary | std::ios::trunc);
    report << "{\"access_units\":" << units.size()
           << ",\"sample_first_idr_index\":" << idr
           << ",\"clean_decode_results\":[";
    for (size_t i = 0; i < clean.decode_results.size(); ++i) {
      if (i) report << ',';
      report << clean.decode_results[i];
    }
    report << "],\"corrupt_decode_results\":[";
    for (size_t i = 0; i < corrupt.decode_results.size(); ++i) {
      if (i) report << ',';
      report << corrupt.decode_results[i];
    }
    report << "],\"clean_frames\":" << clean.frames.size()
           << ",\"corrupt_frames\":" << corrupt.frames.size()
           << ",\"mismatching_frames\":" << mismatching_frames
           << ",\"max_mean_absolute_error\":" << max_mae
           << ",\"damaged_frame_rejected\":" << (damaged_frame_rejected ? "true" : "false")
           << ",\"damaged_frame_delivered\":" << (damaged_frame_delivered ? "true" : "false")
           << ",\"multi_au_frames\":" << multi.frames.size()
           << ",\"multi_au_error_returned\":" << (multi_error_returned ? "true" : "false")
           << ",\"multi_au_valid_delivered\":" << (multi_valid_delivered ? "true" : "false")
           << ",\"multi_au_covered\":" << (multi_covered ? "true" : "false")
           << ",\"bad_idr_rejected\":" << (bad_idr_rejected ? "true" : "false")
           << ",\"bad_idr_delivered\":" << (bad_idr_delivered ? "true" : "false")
           << ",\"recovered_after_bad_idr\":" << (recovered_after_bad_idr ? "true" : "false")
           << ",\"native_clean_frames\":" << native_clean.frames.size()
           << ",\"native_corrupt_frames\":" << native_corrupt.frames.size()
           << ",\"native_damaged_rejected\":" << (native_rejected ? "true" : "false")
           << ",\"native_damaged_delivered\":" << (native_delivered ? "true" : "false")
           << ",\"decoder_recovery_events\":" << recovery.size()
           << ",\"decoder_recovery_failures\":" << recovery_failures
           << ",\"decoder_recovery_p50_us\":" << percentile(0.50)
           << ",\"decoder_recovery_p95_us\":" << percentile(0.95)
           << ",\"decoder_recovery_scope\":\"native decoder only; no RTP, FIR or DWM\""
           << ",\"reproduced\":" << (mismatching_frames ? "true" : "false") << "}\n";
    if (clean.frames.size() != 3 ||
        std::any_of(clean.decode_results.begin(), clean.decode_results.end(),
                    [](int result) { return result < 0; })) {
      std::cerr << "NVDEC_CLEAN_PATH_REGRESSED\n";
      return 6;
    }
    if (!damaged_frame_rejected || damaged_frame_delivered) {
      std::cerr << "NVDEC_ERROR_REJECTION_FAILED corrupt_decode_result="
                << corrupt.decode_results[1]
                << " damaged_frame_delivered=" << damaged_frame_delivered << "\n";
      return 5;
    }
    if (recovery_failures) {
      std::cerr << "NVDEC_RECOVERY_EVENTS_FAILED failures=" << recovery_failures
                << " of " << recovery.size() << "\n";
      return 7;
    }
    std::cout << "NVDEC_SAMPLE clean_frames=" << clean.frames.size()
              << " corrupt_frames=" << corrupt.frames.size()
              << " mismatching_frames=" << mismatching_frames
              << " max_mae=" << max_mae << "\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "NVDEC sample harness failed: " << error.what() << "\n";
    return 4;
  }
}
