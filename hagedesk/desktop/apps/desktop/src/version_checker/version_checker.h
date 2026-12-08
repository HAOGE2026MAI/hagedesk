/*
 * @Author: DI JUNKUN
 * @Date: 2025-11-11
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VERSION_CHECKER_H_
#define _VERSION_CHECKER_H_

#include <nlohmann/json_fwd.hpp>
#include <app_version.h>
#include <string>
#include <variant>

namespace crossdesk {

inline constexpr char kUpdateServerHost[] = "desk.hage.pw:8443";
enum class UpdateCheckError { Failed, CertificateVerification };
using UpdateCheckResult = std::variant<UpdateCheckError, VersionInfo>;

void SetUpdateServerTlsConfig(std::string hub_base_url,
                              std::string custom_ca_pem);
std::optional<VersionInfo> ParseVersionInfo(const nlohmann::json& json);
UpdateCheckResult CheckUpdate();

}  // namespace crossdesk

#endif
