#include <cstring>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>

#include <display_stream_id.h>
#include <file_transfer_format.h>
#include <remote_action.h>
#include <stream_names.h>

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << message << '\n';
  return false;
}

}  // namespace

int main() {
  bool ok = true;

  ok &= Expect(static_cast<int>(crossdesk::ControlType::invalid) == -1 &&
                   static_cast<int>(crossdesk::ControlType::mouse) == 0 &&
                   static_cast<int>(crossdesk::ControlType::keyboard) == 1 &&
                   static_cast<int>(crossdesk::ControlType::audio_capture) == 2 &&
                   static_cast<int>(crossdesk::ControlType::host_infomation) == 3 &&
                   static_cast<int>(crossdesk::ControlType::display_id) == 4 &&
                   static_cast<int>(crossdesk::ControlType::service_status) == 5 &&
                   static_cast<int>(crossdesk::ControlType::service_command) == 6 &&
                   static_cast<int>(crossdesk::ControlType::keyboard_state) == 7 &&
                   static_cast<int>(crossdesk::ControlType::cursor_state) == 8 &&
                   static_cast<int>(crossdesk::ControlType::privacy_command) == 9 &&
                   static_cast<int>(crossdesk::ControlType::privacy_status) == 10 &&
                   static_cast<int>(crossdesk::ControlType::cursor_image) == 20,
               "ControlType wire values changed");
  ok &= Expect(static_cast<int>(crossdesk::RemoteCursorShape::default_cursor) ==
                       0 &&
                   static_cast<int>(crossdesk::RemoteCursorShape::pointer) == 3 &&
                   static_cast<int>(crossdesk::RemoteCursorShape::nwse_resize) ==
                       28,
               "remote cursor wire values changed");
  ok &= Expect(sizeof(crossdesk::FileChunkHeader) == 31 &&
                   sizeof(crossdesk::FileTransferAck) == 28,
               "file transfer wire structure size changed");

  crossdesk::RemoteAction unset_action{};
  ok &= Expect(unset_action.type == crossdesk::ControlType::invalid,
               "default RemoteAction should be invalid");
  ok &= Expect(unset_action.to_json().empty(),
               "invalid RemoteAction should not be serialized");

  crossdesk::RemoteAction parsed_invalid{};
  ok &= Expect(!parsed_invalid.from_json("{\"type\":-1}"),
               "invalid RemoteAction JSON should be rejected");

  crossdesk::RemoteAction unknown_action{};
  unknown_action.type = static_cast<crossdesk::ControlType>(999);
  ok &= Expect(unknown_action.to_json().empty(),
               "unknown RemoteAction type should not be serialized");

  crossdesk::RemoteAction mouse{};
  mouse.type = crossdesk::ControlType::mouse;
  mouse.m = {0.25f, 0.75f, -1, crossdesk::MouseFlag::wheel_vertical};
  crossdesk::RemoteAction parsed_mouse{};
  ok &= Expect(parsed_mouse.from_json(mouse.to_json()),
               "mouse JSON should decode");
  ok &= Expect(parsed_mouse.type == crossdesk::ControlType::mouse &&
                   parsed_mouse.m.x == mouse.m.x &&
                   parsed_mouse.m.y == mouse.m.y &&
                   parsed_mouse.m.s == mouse.m.s &&
                   parsed_mouse.m.flag == mouse.m.flag,
               "mouse JSON round trip changed fields");

  crossdesk::RemoteAction cursor{};
  cursor.type = crossdesk::ControlType::cursor_state;
  cursor.cs = {42, true, crossdesk::RemoteCursorShape::pointer,
               true, 0.25f, 0.75f, 0.001f, -0.002f, 1, true,
               crossdesk::CursorRenderMode::separate,
               crossdesk::CursorHiddenReason::unspecified, UINT64_MAX};
  crossdesk::RemoteAction parsed_cursor{};
  ok &= Expect(parsed_cursor.from_json(cursor.to_json()) &&
                   parsed_cursor.type == crossdesk::ControlType::cursor_state &&
                   parsed_cursor.cs.seq == cursor.cs.seq &&
                   parsed_cursor.cs.visible == cursor.cs.visible &&
                   parsed_cursor.cs.shape == cursor.cs.shape &&
                   parsed_cursor.cs.position_valid &&
                   parsed_cursor.cs.x == cursor.cs.x &&
                   parsed_cursor.cs.y == cursor.cs.y &&
                   parsed_cursor.cs.visual_offset_x ==
                       cursor.cs.visual_offset_x &&
                   parsed_cursor.cs.visual_offset_y ==
                       cursor.cs.visual_offset_y &&
                   parsed_cursor.cs.display_id == cursor.cs.display_id &&
                   parsed_cursor.cs.position_update &&
                   parsed_cursor.cs.image_id == UINT64_MAX,
               "cursor state JSON round trip changed position fields");

  crossdesk::RemoteAction legacy_cursor{};
  ok &= Expect(legacy_cursor.from_json(
                   "{\"type\":8,\"cursor_state\":{\"seq\":1,"
                   "\"visible\":true,\"shape\":0}}") &&
                   !legacy_cursor.cs.position_valid &&
                   legacy_cursor.cs.position_update &&
                   legacy_cursor.cs.display_id == -1 &&
                   legacy_cursor.cs.image_id == 0,
               "legacy cursor state JSON should remain compatible");

  crossdesk::RemoteAction shape_only_cursor{};
  shape_only_cursor.type = crossdesk::ControlType::cursor_state;
  shape_only_cursor.cs = cursor.cs;
  shape_only_cursor.cs.position_update = false;
  crossdesk::RemoteAction parsed_shape_only_cursor{};
  ok &= Expect(parsed_shape_only_cursor.from_json(
                   shape_only_cursor.to_json()) &&
                   !parsed_shape_only_cursor.cs.position_update &&
                   parsed_shape_only_cursor.cs.shape == cursor.cs.shape,
               "shape-only cursor state should preserve update semantics");

  crossdesk::RemoteAction image{};
  image.type = crossdesk::ControlType::cursor_image;
  image.cursor_bitmap = {UINT64_MAX, 32, 24, 6, 24, 1.5f, "aGVsbG8="};
  crossdesk::RemoteAction parsed_image{};
  ok &= Expect(parsed_image.from_json(image.to_json()) &&
                   parsed_image.type == crossdesk::ControlType::cursor_image &&
                   parsed_image.cursor_bitmap.image_id == UINT64_MAX &&
                   parsed_image.cursor_bitmap.width == 32 &&
                   parsed_image.cursor_bitmap.height == 24 &&
                   parsed_image.cursor_bitmap.hotspot_x == 6 &&
                   parsed_image.cursor_bitmap.hotspot_y == 24 &&
                   parsed_image.cursor_bitmap.scale_factor == 1.5f &&
                   parsed_image.cursor_bitmap.data == "aGVsbG8=",
               "cursor image wire metadata changed during round trip");
  ok &= Expect(parsed_image.from_json(
                   R"({"type":20,"image_id":18446744073709551615,"width":32,"height":24,"hotspot_x":-1,"hotspot_y":25,"encoding":"png","data":"AAAA"})") &&
                   parsed_image.cursor_bitmap.image_id == UINT64_MAX &&
                   parsed_image.cursor_bitmap.hotspot_x == 0 &&
                   parsed_image.cursor_bitmap.hotspot_y == 24 &&
                   parsed_image.cursor_bitmap.scale_factor == 1.0f,
               "cursor image numeric ID, optional scale or hotspot bounds changed");
  ok &= Expect(!parsed_image.from_json(
                   R"({"type":20,"image_id":"18446744073709551616","width":32,"height":24,"hotspot_x":0,"hotspot_y":0,"encoding":"png","data":"AAAA"})") &&
                   !parsed_image.from_json(
                   R"({"type":20,"image_id":"0","width":32,"height":24,"hotspot_x":0,"hotspot_y":0,"encoding":"png","data":"AAAA"})") &&
                   !parsed_image.from_json(
                   R"({"type":20,"image_id":"1","width":257,"height":24,"hotspot_x":0,"hotspot_y":0,"encoding":"png","data":"AAAA"})") &&
                   !parsed_image.from_json(
                   R"({"type":20,"image_id":"1","width":32,"height":24,"hotspot_x":0,"hotspot_y":0,"encoding":"gif","data":"AAAA"})"),
               "invalid cursor image metadata must be rejected");
  image.cursor_bitmap.data.assign(crossdesk::kMaxCursorImageBase64 + 1, 'A');
  ok &= Expect(image.to_json().empty(), "oversize cursor image must not be sent");
  const auto oversized_image =
      std::string(R"({"type":20,"image_id":"1","width":32,"height":24,"hotspot_x":0,"hotspot_y":0,"encoding":"png","data":")") +
      image.cursor_bitmap.data + R"("})";
  ok &= Expect(!parsed_image.from_json(oversized_image),
               "oversize cursor image must not be accepted");

  crossdesk::RemoteAction command{};
  command.type = crossdesk::ControlType::service_command;
  command.c.flag = crossdesk::ServiceCommandFlag::send_sas;
  crossdesk::RemoteAction parsed_command{};
  ok &= Expect(parsed_command.from_json(command.to_json()) &&
                   parsed_command.type ==
                       crossdesk::ControlType::service_command &&
                   parsed_command.c.flag ==
                       crossdesk::ServiceCommandFlag::send_sas,
               "service command JSON round trip failed");

  char display_name[] = "Built-in Display";
  char* display_names[] = {display_name};
  int left[] = {0};
  int top[] = {0};
  int right[] = {2560};
  int bottom[] = {1600};
  crossdesk::RemoteAction host{};
  host.type = crossdesk::ControlType::host_infomation;
  std::strcpy(host.i.host_name, "Test Mac");
  std::strcpy(host.i.app_version, "1.5.3-2-20260928");
  host.i.platform = crossdesk::HostPlatform::MacOS;
  host.i.host_name_size = std::strlen(host.i.host_name);
  host.i.display_list = display_names;
  host.i.display_num = 1;
  host.i.left = left;
  host.i.top = top;
  host.i.right = right;
  host.i.bottom = bottom;
  crossdesk::RemoteAction parsed_host{};
  ok &= Expect(parsed_host.from_json(host.to_json()) &&
                   parsed_host.i.display_num == 1 &&
                   std::string(parsed_host.i.host_name) == "Test Mac" &&
                   std::string(parsed_host.i.app_version) == "1.5.3-2-20260928" &&
                   parsed_host.i.platform == crossdesk::HostPlatform::MacOS &&
                   std::string(parsed_host.i.display_list[0]) ==
                       "Built-in Display" &&
                   parsed_host.i.right[0] == 2560 &&
                   parsed_host.i.bottom[0] == 1600,
               "host information JSON round trip failed");
  crossdesk::FreeRemoteAction(parsed_host);

  auto advertised = crossdesk::MakeHostInformation("Host", {}, true,
                                                   "1.5.3-20260928");
  advertised.i.supports_cursor_image = true;
  advertised.i.uses_wayland_pointer = true;
  advertised.i.supports_color_444 = true;
  const auto advertised_json = advertised.to_json();
  ok &= Expect(advertised_json.find("\"supports_color_444\":true") !=
                   std::string::npos,
               "host information should advertise supports_color_444 when enabled");
  ok &= Expect(parsed_host.from_json(advertised_json) &&
                   std::string(parsed_host.i.app_version) == "1.5.3-20260928" &&
                   parsed_host.i.supports_cursor_image &&
                   parsed_host.i.uses_wayland_pointer &&
                   parsed_host.i.supports_color_444,
               "host information should advertise cursor images, Wayland pointer, and 4:4:4 color");
  crossdesk::FreeRemoteAction(parsed_host);
  crossdesk::FreeRemoteAction(advertised);

  // VideoSettings optional color_444 field: omitted when false, round-tripped when true,
  // and safely defaulted to false for legacy peers.
  {
    crossdesk::RemoteAction vs_420{};
    vs_420.type = crossdesk::ControlType::video_settings;
    vs_420.vs = {2, 60, 2, 7, false, false};
    const auto json_420 = vs_420.to_json();
    ok &= Expect(json_420.find("color_444") == std::string::npos,
                 "video_settings must omit color_444 when false for legacy compatibility");
    crossdesk::RemoteAction parsed_vs{};
    ok &= Expect(parsed_vs.from_json(json_420) &&
                     parsed_vs.type == crossdesk::ControlType::video_settings &&
                     parsed_vs.vs.quality == 2 &&
                     parsed_vs.vs.frame_rate == 60 &&
                     parsed_vs.vs.preference == 2 &&
                     parsed_vs.vs.request_id == 7 &&
                     !parsed_vs.vs.color_444,
                 "video_settings 4:2:0 round trip failed");

    crossdesk::RemoteAction vs_444{};
    vs_444.type = crossdesk::ControlType::video_settings;
    vs_444.vs = {2, 60, 1, 8, false, true};
    const auto json_444 = vs_444.to_json();
    ok &= Expect(json_444.find("\"color_444\":true") != std::string::npos,
                 "video_settings must serialize color_444 when true");
    ok &= Expect(parsed_vs.from_json(json_444) &&
                     parsed_vs.vs.request_id == 8 &&
                     parsed_vs.vs.color_444,
                 "video_settings 4:4:4 round trip failed");

    crossdesk::RemoteAction status_444{};
    status_444.type = crossdesk::ControlType::video_settings_status;
    status_444.vs = {2, 60, 1, 8, true, true};
    const auto status_json = status_444.to_json();
    ok &= Expect(parsed_vs.from_json(status_json) &&
                     parsed_vs.type == crossdesk::ControlType::video_settings_status &&
                     parsed_vs.vs.accepted &&
                     parsed_vs.vs.color_444,
                 "video_settings_status 4:4:4 round trip failed");

    ok &= Expect(parsed_vs.from_json(
                     R"({"type":12,"video_settings":{"quality":2,"frame_rate":60,"preference":2,"request_id":9,"accepted":true}})") &&
                     parsed_vs.vs.accepted && !parsed_vs.vs.color_444 &&
                     parsed_vs.vs.change_cause == 0 &&
                     parsed_vs.vs.fallback_reason == 0 &&
                     parsed_vs.vs.actual_width == 0 &&
                     parsed_vs.vs.actual_height == 0,
                 "legacy video_settings_status without optional fields must default safely");

    // Optional fallback/cause/actual dimensions round-trip and omit when zero.
    ok &= Expect(status_json.find("fallback_reason") == std::string::npos &&
                     status_json.find("change_cause") == std::string::npos &&
                     status_json.find("actual_width") == std::string::npos,
                 "zero optional video_settings fields must stay omitted for legacy wire compatibility");

    crossdesk::RemoteAction status_fallback{};
    status_fallback.type = crossdesk::ControlType::video_settings_status;
    status_fallback.vs = {
        2, 60, 1, 10, false, false,
        static_cast<int>(crossdesk::VideoSettingsChangeCause::kRouteChange),
        static_cast<int>(crossdesk::VideoSettingsFallbackReason::kColor444Unsupported),
        2560, 1440};
    const auto fb_json = status_fallback.to_json();
    ok &= Expect(fb_json.find("\"change_cause\":\"route_change\"") != std::string::npos &&
                     fb_json.find("\"fallback_reason\":\"color_444_unsupported\"") != std::string::npos &&
                     fb_json.find("\"actual_width\":2560") != std::string::npos &&
                     fb_json.find("\"actual_height\":1440") != std::string::npos,
                 "video_settings_status must serialize non-zero cause/fallback/actual size");
    ok &= Expect(parsed_vs.from_json(fb_json) &&
                     !parsed_vs.vs.accepted && !parsed_vs.vs.color_444 &&
                     parsed_vs.vs.change_cause ==
                         static_cast<int>(crossdesk::VideoSettingsChangeCause::kRouteChange) &&
                     parsed_vs.vs.fallback_reason ==
                         static_cast<int>(crossdesk::VideoSettingsFallbackReason::kColor444Unsupported) &&
                     parsed_vs.vs.actual_width == 2560 &&
                     parsed_vs.vs.actual_height == 1440,
                 "video_settings_status fallback/cause/actual size round trip failed");

    ok &= Expect(parsed_vs.from_json(
                     R"({"type":12,"video_settings":{"quality":2,"frame_rate":60,"preference":1,"request_id":11,"accepted":true,"change_cause":"future_reason","fallback_reason":"future_fallback"}})") &&
                     parsed_vs.vs.accepted &&
                     parsed_vs.vs.change_cause == 0 &&
                     parsed_vs.vs.fallback_reason == 0,
                 "unknown future video_settings reason tokens must fall back cleanly");
  }

  // A display model is optional: advertised only when known, so peers that
  // predate the field still read exactly the message they always did.
  {
    crossdesk::HostDisplay named{"DISPLAY1", 0, 0, 2560, 1440};
    named.model = "P6";
    crossdesk::HostDisplay unnamed{"DISPLAY2", 2560, 0, 4480, 1440};
    auto with_model = crossdesk::MakeHostInformation("Host", {named, unnamed}, true);
    const auto message = with_model.to_json();
    ok &= Expect(message.find("\"model\":\"P6\"") != std::string::npos,
                 "host information should advertise a known display model");
    crossdesk::RemoteAction parsed{};
    ok &= Expect(parsed.from_json(message) && parsed.i.display_num == 2 &&
                     std::string(parsed.i.display_models[0]) == "P6" &&
                     std::string(parsed.i.display_models[1]).empty(),
                 "display model should survive the host information round trip");
    crossdesk::FreeRemoteAction(parsed);
    crossdesk::FreeRemoteAction(with_model);

    auto legacy = crossdesk::MakeHostInformation("Host", {unnamed}, true);
    ok &= Expect(legacy.to_json().find("\"model\"") == std::string::npos,
                 "a host without display models must send the legacy message");
    crossdesk::FreeRemoteAction(legacy);

    crossdesk::HostDisplay messy{"DISPLAY3", 0, 0, 1920, 1080};
    messy.model = std::string("A\nB") + std::string(100, 'x');
    auto bounded = crossdesk::MakeHostInformation("Host", {messy}, true);
    ok &= Expect(parsed.from_json(bounded.to_json()) &&
                     std::string(parsed.i.display_models[0]) ==
                         "AB" + std::string(62, 'x'),
                 "a display model must be shortened to a printable caption");
    crossdesk::FreeRemoteAction(parsed);
    crossdesk::FreeRemoteAction(bounded);
  }

  // The platform is optional metadata, not a requirement for connecting.
  for (const auto& platform : std::vector<std::string>{
           "windows", "linux", "macos", "ios", "android", "harmonyos", "unknown"}) {
    advertised = crossdesk::MakeHostInformation(
        "Host", {}, true, "1.5.3-20260928",
        crossdesk::ParseHostPlatform(platform));
    const auto message = advertised.to_json();
    ok &= Expect(message.find("\"platform\":\"" + platform + "\"") !=
                     std::string::npos,
                 "host factory must advertise the canonical platform string");
    ok &= Expect(parsed_host.from_json(message) &&
                     crossdesk::HostPlatformName(parsed_host.i.platform) == platform,
                 "host platform must survive a JSON round trip");
    crossdesk::FreeRemoteAction(parsed_host);
    crossdesk::FreeRemoteAction(advertised);
  }

  for (const auto& platform_field : std::vector<std::string>{
           "", ",\"platform\":null", ",\"platform\":123", ",\"platform\":true",
           ",\"platform\":[]", ",\"platform\":{}", ",\"platform\":\"\"",
           ",\"platform\":\"future-os\"", ",\"platform\":\"windows\\u0000extra\"",
           ",\"platform\":\"" + std::string(256, 'x') + "\""}) {
    const auto message =
        "{\"type\":3,\"host_info\":{\"host_name\":\"Legacy\","
        "\"display_num\":1,\"displays\":[{\"name\":\"Screen\",\"left\":0,"
        "\"top\":0,\"right\":1920,\"bottom\":1080}]" + platform_field + "}}";
    parsed_host.i.platform = crossdesk::HostPlatform::Windows;
    ok &= Expect(parsed_host.from_json(message) &&
                     parsed_host.i.platform == crossdesk::HostPlatform::Unknown &&
                     !parsed_host.i.supports_cursor_image && !parsed_host.i.uses_wayland_pointer &&
                     std::string(parsed_host.i.host_name) == "Legacy" &&
                     parsed_host.i.display_num == 1 &&
                     parsed_host.i.right[0] == 1920 && parsed_host.i.bottom[0] == 1080,
                 "missing or invalid platform must be unknown without losing host info");
    crossdesk::FreeRemoteAction(parsed_host);
  }
  advertised = crossdesk::MakeHostInformation("Legacy", {}, false);
  ok &= Expect(advertised.i.platform == crossdesk::HostPlatform::Unknown &&
                   advertised.to_json().find("\"platform\":\"unknown\"") !=
                       std::string::npos,
               "unspecified platform must be advertised as unknown");
  crossdesk::FreeRemoteAction(advertised);

  // Missing and malformed optional versions must not break legacy host info.
  for (const auto& version_field : std::vector<std::string>{
           "", ",\"app_version\":null", ",\"app_version\":123",
           ",\"app_version\":\"\"",
           ",\"app_version\":\"1.5.3\\u0000unexpected\"",
           ",\"app_version\":\"" + std::string(64, '1') + "\""}) {
    const auto message =
        "{\"type\":3,\"host_info\":{\"host_name\":\"Legacy\","
        "\"display_num\":0,\"displays\":[]" + version_field + "}}";
    ok &= Expect(parsed_host.from_json(message) &&
                     parsed_host.i.app_version[0] == '\0',
                 "unknown optional app version should remain empty");
    crossdesk::FreeRemoteAction(parsed_host);
  }
  advertised = crossdesk::MakeHostInformation("Host", {}, false,
                                              std::string(64, '1'));
  ok &= Expect(advertised.i.app_version[0] == '\0',
               "oversized app version must not be truncated");
  crossdesk::FreeRemoteAction(advertised);

  const std::string name = "example.txt";
  const std::string payload = "CrossDesk wire";
  const auto encoded = crossdesk::EncodeFileChunk(
      17, 0, payload.size(), payload.data(),
      static_cast<uint32_t>(payload.size()), &name, true, true);
  crossdesk::FileChunkView chunk;
  ok &= Expect(crossdesk::DecodeFileChunk(
                   encoded.data(), encoded.size(), &chunk),
               "file chunk should decode");
  ok &= Expect(chunk.header.file_id == 17 && chunk.file_name == name &&
                   chunk.payload_size == payload.size() &&
                   std::memcmp(chunk.payload, payload.data(), payload.size()) ==
                       0,
               "file chunk round trip changed fields");
  ok &= Expect(!crossdesk::DecodeFileChunk(
                   encoded.data(), encoded.size() - 1, &chunk),
               "truncated file chunk should be rejected");
  ok &= Expect(crossdesk::EncodeFileChunk(
                   17, payload.size() + 1, payload.size(), nullptr, 0, nullptr,
                   false, false)
                   .empty(),
               "file chunk offset beyond total size should be rejected");
  ok &= Expect(crossdesk::EncodeFileChunk(
                   17, payload.size(), payload.size(), payload.data(), 1,
                   nullptr, false, false)
                   .empty(),
               "file chunk payload beyond remaining size should be rejected");
  ok &= Expect(crossdesk::EncodeFileChunk(
                   17, 0, 1, nullptr, 1, nullptr, false, false)
                   .empty(),
               "non-empty file chunk with null payload should be rejected");
  const std::string oversized_name(
      static_cast<std::size_t>(std::numeric_limits<uint16_t>::max()) + 1,
      'x');
  ok &= Expect(crossdesk::EncodeFileChunk(
                   17, 0, 0, nullptr, 0, &oversized_name, true, true)
                   .empty(),
               "oversized file name should be rejected");

  crossdesk::FileTransferAck ack{};
  ack.magic = crossdesk::kFileAckMagic;
  ack.file_id = 17;
  ack.acked_offset = payload.size();
  ack.total_size = payload.size();
  ack.flags = 1;
  const auto encoded_ack = crossdesk::EncodeFileTransferAck(ack);
  crossdesk::FileTransferAck decoded_ack{};
  ok &= Expect(crossdesk::DecodeFileTransferAck(
                   encoded_ack.data(), encoded_ack.size(), &decoded_ack) &&
                   decoded_ack.file_id == ack.file_id &&
                   decoded_ack.acked_offset == ack.acked_offset &&
                   decoded_ack.flags == ack.flags,
               "file acknowledgement round trip failed");
  ok &= Expect(!crossdesk::DecodeFileTransferAck(
                   encoded_ack.data(), encoded_ack.size() - 1, &decoded_ack),
               "short file acknowledgement should be rejected");
  auto invalid_ack = encoded_ack;
  crossdesk::FileTransferAck invalid_ack_value = ack;
  invalid_ack_value.acked_offset = invalid_ack_value.total_size + 1;
  invalid_ack =
      crossdesk::EncodeFileTransferAck(invalid_ack_value);
  ok &= Expect(!crossdesk::DecodeFileTransferAck(
                   invalid_ack.data(), invalid_ack.size(), &decoded_ack),
               "file acknowledgement beyond total size should be rejected");

  ok &= Expect(std::string(crossdesk::kControlStream) ==
                       "control_data" &&
                   std::string(crossdesk::kFileFeedbackStream) ==
                       "file_feedback",
               "stream names changed");
  ok &= Expect(crossdesk::MakeDisplayStreamId(0) == "Display1" &&
                   crossdesk::MakeDisplayStreamId(2) == "Display3" &&
                   crossdesk::IsRegisteredDisplayStreamId("Display2", 2) &&
                   !crossdesk::IsRegisteredDisplayStreamId("Display3", 2),
               "display stream identifiers changed");
  ok &= Expect(crossdesk::ResolveDisplayStreamId(nullptr, 1) == "Display1" &&
                   crossdesk::ResolveDisplayStreamId("invalid", 3, 1) ==
                       "Display2",
               "display stream fallback changed");
  return ok ? 0 : 1;
}
