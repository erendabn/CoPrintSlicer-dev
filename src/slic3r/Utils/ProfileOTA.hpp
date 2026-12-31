#pragma once

#include <cstdint>
#include <string>

namespace Slic3r {

struct ProfileOtaManifest {
    std::string   vendor;
    std::string   profile_version;
    std::string   min_app_version;
    std::string   file_url;
    std::string   file_sha256;
    std::uint64_t file_size = 0;
    bool          force     = false;
    std::string   changelog;
};

enum class ProfileOtaDecision {
    Download,
    UpToDate,
    AppTooOld,
    Invalid
};

// Parse the profile OTA manifest JSON. Required fields: vendor, profile_version,
// min_app_version, file_url, file_sha256, file_size. force and changelog are optional.
bool parse_profile_ota_manifest(const std::string& json_text, ProfileOtaManifest& out, std::string& error);

// Decide whether a parsed manifest should be downloaded.
// profile_version must be strictly newer than installed_profile_version.
// min_app_version must be less than or equal to app_version.
ProfileOtaDecision evaluate_profile_ota(const ProfileOtaManifest& manifest,
                                        const std::string& installed_profile_version,
                                        const std::string& app_version);

std::string profile_ota_sha256_hex(const std::string& bytes);

// True only when the file exists, its size matches, and its SHA-256 matches
// expected_sha256 (hex, case-insensitive).
bool profile_ota_file_matches(const std::string& path,
                              std::uint64_t expected_size,
                              const std::string& expected_sha256,
                              std::string& error);

} // namespace Slic3r
