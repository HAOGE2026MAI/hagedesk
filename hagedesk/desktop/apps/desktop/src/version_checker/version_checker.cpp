/*
 * @Author: DI JUNKUN
 * @Date: 2025-11-11
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#include "version_checker.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "rd_log.h"
#include "linux_update_download.h"
#ifndef __OHOS__
#include "updater/update_core.h"
#include "updater/update_platform.h"
#endif

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace crossdesk {

namespace {

std::mutex g_update_tls_mutex;
std::string g_update_hub_url;
std::string g_update_ca_pem;

void LogHttpError(const httplib::Result& result) {
  LOG_WARN("Failed to fetch version.json: error={}, message={}",
           static_cast<int>(result.error()), httplib::to_string(result.error()));
  // The 0.22 header used on Win32 has neither the version-number macro
  // nor the per-request OpenSSL diagnostics.
#if defined(CPPHTTPLIB_OPENSSL_SUPPORT) && defined(CPPHTTPLIB_VERSION_NUM)
  LOG_WARN("version.json SSL error={}, OpenSSL error={}", result.ssl_error(),
           result.ssl_openssl_error());
#endif
}

#if defined(CPPHTTPLIB_OPENSSL_SUPPORT) && defined(__linux__)
bool PathExists(const std::string& path) {
  if (path.empty()) {
    return false;
  }

  std::error_code ec;
  return std::filesystem::exists(path, ec);
}

std::string GetEnvPathIfExists(const char* key) {
  const char* value = std::getenv(key);
  if (!value) {
    return "";
  }

  const std::string path = value;
  return PathExists(path) ? path : "";
}

std::string FindFirstExistingPath(
    const std::vector<std::string>& candidates) {
  for (const auto& candidate : candidates) {
    if (PathExists(candidate)) {
      return candidate;
    }
  }
  return "";
}

void ConfigureLinuxCaCerts(httplib::Client* cli) {
  const std::string ca_file = [&]() {
    const std::string env_path = GetEnvPathIfExists("SSL_CERT_FILE");
    if (!env_path.empty()) {
      return env_path;
    }

    return FindFirstExistingPath({
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/cert.pem",
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    });
  }();

  const std::string ca_dir = [&]() {
    const std::string env_path = GetEnvPathIfExists("SSL_CERT_DIR");
    if (!env_path.empty()) {
      return env_path;
    }

    return FindFirstExistingPath({
        "/etc/ssl/certs",
        "/etc/pki/tls/certs",
        "/etc/openssl/certs",
    });
  }();

  if (ca_file.empty() && ca_dir.empty()) {
    LOG_WARN("No Linux CA bundle found for version.json request; relying on OpenSSL defaults");
    return;
  }

  cli->set_ca_cert_path(ca_file, ca_dir);
  LOG_DEBUG("Configured version.json TLS CA bundle: file={}, dir={}",
            ca_file.empty() ? "<none>" : ca_file,
            ca_dir.empty() ? "<none>" : ca_dir);
}
#endif

}  // namespace

void SetUpdateServerTlsConfig(std::string hub_base_url,
                              std::string custom_ca_pem) {
  {
    std::lock_guard<std::mutex> lock(g_update_tls_mutex);
    g_update_hub_url = hub_base_url;
    g_update_ca_pem = custom_ca_pem;
  }
#ifndef __OHOS__
  updater::SetDownloadTlsConfig(std::move(hub_base_url),
                                std::move(custom_ca_pem));
#endif
}

UpdateCheckResult CheckUpdate() {
  std::string base_url;
  std::string custom_ca_pem;
  {
    std::lock_guard<std::mutex> lock(g_update_tls_mutex);
    base_url = g_update_hub_url;
    custom_ca_pem = g_update_ca_pem;
  }
  if (base_url.empty()) {
    base_url = std::string("https://") + kUpdateServerHost;
  }
  httplib::Client cli(base_url);

  cli.set_connection_timeout(5);
  cli.set_read_timeout(5);
  cli.set_write_timeout(5);
  cli.set_max_timeout(std::chrono::seconds(15));
  cli.set_follow_location(false);

#if defined(CPPHTTPLIB_OPENSSL_SUPPORT)
  if (!custom_ca_pem.empty()) {
    cli.load_ca_cert_store(custom_ca_pem.data(), custom_ca_pem.size());
  }
#if defined(__linux__)
  else {
    ConfigureLinuxCaCerts(&cli);
  }
#endif
#endif

  auto res = cli.Get("/version.json");
  if (res) {
    if (res->status == 200) {
      try {
        const auto manifest = nlohmann::json::parse(res->body);
        auto info = ParseVersionInfo(manifest);
        if (info) {
#if defined(__OHOS__)
          // A Linux package cannot be installed by Harmony's package manager.
          // Until the manifest has a Harmony artifact, use the release website.
          info->download_url = "https://desk.hage.pw:8443";
#elif defined(__linux__)
          std::string architecture;
#if defined(__x86_64__)
          architecture = "amd64";
#elif defined(__aarch64__)
          architecture = "arm64";
#endif
          std::error_code error;
          const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
          info->download_url = LinuxUpdateDownloadUrl(
              manifest, *info, architecture,
              error ? std::filesystem::path{} : executable.parent_path());
#endif
#ifndef __OHOS__
          const auto platform = updater::PlatformKey(updater::ExecutablePath(),
#if CROSSDESK_PORTABLE
                                                     true
#else
                                                     false
#endif
          );
#if !defined(__linux__)
          info->download_url = updater::DownloadUrl(manifest.dump(), platform, info->version);
#endif
#if !CROSSDESK_PORTABLE || defined(_WIN32)
          if (updater::DownloadUrl(manifest.dump(), platform, info->version) != "https://desk.hage.pw:8443")
            info->update_envelope = updater::SignedDownload(manifest.dump(), platform);
#endif
#endif
          LOG_INFO("Fetched version.json: latest_version={}, releaseDate={}, patch={}",
                   info->version, info->release_date, info->patch);
          return std::move(*info);
        }
        LOG_WARN("version.json does not contain a valid version");
      } catch (const std::exception& e) {
        LOG_WARN("Failed to parse version.json: {}", e.what());
      }
    } else {
      LOG_WARN("Failed to fetch version.json: HTTP status={}", res->status);
    }
  } else {
    LogHttpError(res);
    if (res.error() == httplib::Error::SSLServerVerification ||
        res.error() == httplib::Error::SSLServerHostnameVerification) {
      return UpdateCheckError::CertificateVerification;
    }
  }
  return UpdateCheckError::Failed;
}

}  // namespace crossdesk
