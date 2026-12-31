#include "ProfileOTA.hpp"

#include "libslic3r/Semver.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>
#include <openssl/sha.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <iomanip>
#include <iterator>
#include <sstream>

namespace Slic3r {
namespace {

std::string to_lower_hex(const unsigned char* hash, unsigned int length)
{
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < length; ++i)
        out << std::setw(2) << static_cast<unsigned int>(hash[i]);
    return out.str();
}

std::string lower_copy(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

bool read_required_string(const nlohmann::json& json, const char* key, std::string& out, std::string& error)
{
    if (!json.contains(key) || !json.at(key).is_string()) {
        error = std::string("missing or invalid ") + key;
        return false;
    }
    out = json.at(key).get<std::string>();
    if (out.empty()) {
        error = std::string("empty ") + key;
        return false;
    }
    return true;
}

Semver parse_version_or_invalid(const std::string& text)
{
    const auto parsed = Semver::parse(text);
    return parsed ? *parsed : Semver::invalid();
}

} // namespace

bool parse_profile_ota_manifest(const std::string& json_text, ProfileOtaManifest& out, std::string& error)
{
    error.clear();
    out = ProfileOtaManifest{};
    nlohmann::json json;
    try {
        json = nlohmann::json::parse(json_text);
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
    if (!json.is_object()) {
        error = "manifest is not an object";
        return false;
    }
    if (!read_required_string(json, "vendor", out.vendor, error))
        return false;
    if (!read_required_string(json, "profile_version", out.profile_version, error))
        return false;
    if (!read_required_string(json, "min_app_version", out.min_app_version, error))
        return false;
    if (!read_required_string(json, "file_url", out.file_url, error))
        return false;
    if (!read_required_string(json, "file_sha256", out.file_sha256, error))
        return false;
    if (!json.contains("file_size")) {
        error = "missing file_size";
        return false;
    }
    try {
        if (json.at("file_size").is_number_unsigned())
            out.file_size = json.at("file_size").get<std::uint64_t>();
        else if (json.at("file_size").is_number_integer()) {
            const auto signed_size = json.at("file_size").get<std::int64_t>();
            if (signed_size < 0) {
                error = "negative file_size";
                return false;
            }
            out.file_size = static_cast<std::uint64_t>(signed_size);
        } else {
            error = "invalid file_size";
            return false;
        }
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
    if (json.contains("force")) {
        if (json.at("force").is_boolean())
            out.force = json.at("force").get<bool>();
        else if (json.at("force").is_string())
            out.force = json.at("force").get<std::string>() == "1";
        else if (json.at("force").is_number_integer())
            out.force = json.at("force").get<int>() != 0;
    }
    if (json.contains("changelog") && json.at("changelog").is_string())
        out.changelog = json.at("changelog").get<std::string>();
    return true;
}

ProfileOtaDecision evaluate_profile_ota(const ProfileOtaManifest& manifest,
                                        const std::string& installed_profile_version,
                                        const std::string& app_version)
{
    const Semver remote  = parse_version_or_invalid(manifest.profile_version);
    const Semver local   = parse_version_or_invalid(installed_profile_version);
    const Semver min_app = parse_version_or_invalid(manifest.min_app_version);
    const Semver app     = parse_version_or_invalid(app_version);
    if (!remote.valid() || !min_app.valid() || !app.valid())
        return ProfileOtaDecision::Invalid;
    if (min_app > app)
        return ProfileOtaDecision::AppTooOld;
    if (!(local < remote))
        return ProfileOtaDecision::UpToDate;
    return ProfileOtaDecision::Download;
}

std::string profile_ota_sha256_hex(const std::string& bytes)
{
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), hash);
    return to_lower_hex(hash, SHA256_DIGEST_LENGTH);
}

bool profile_ota_file_matches(const std::string& path,
                              std::uint64_t expected_size,
                              const std::string& expected_sha256,
                              std::string& error)
{
    error.clear();
    boost::system::error_code ec;
    if (!boost::filesystem::is_regular_file(path, ec)) {
        error = "downloaded file is missing";
        return false;
    }
    const auto actual_size = boost::filesystem::file_size(path, ec);
    if (ec) {
        error = "cannot read downloaded file size";
        return false;
    }
    if (actual_size != expected_size) {
        error = "downloaded file size mismatch";
        return false;
    }
    boost::nowide::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot open downloaded file";
        return false;
    }
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string actual = profile_ota_sha256_hex(bytes);
    if (lower_copy(actual) != lower_copy(expected_sha256)) {
        error = "downloaded file sha256 mismatch";
        return false;
    }
    return true;
}

} // namespace Slic3r
