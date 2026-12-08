#include "minirtc.h"
#include "../ws/ws_client.h"
#ifdef __ANDROID__
#include "../media/mediacodec/android_codec_support.h"
#endif

int MiniRtcSetAndroidJavaVm(void* java_vm) {
#ifdef __ANDROID__
  minirtc::android::SetJavaVm(static_cast<JavaVM*>(java_vm));
  return 0;
#else
  (void)java_vm;
  return -1;
#endif
}

int MiniRtcSetCustomTlsTrust(const char* ca_pem, const char* spki_sha256_hex) {
  minirtc::WsClient::SetCustomTlsTrust(ca_pem ? ca_pem : "",
                                       spki_sha256_hex ? spki_sha256_hex : "");
  return 0;
}
