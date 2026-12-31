#include <catch2/catch_test_macros.hpp>

#include "slic3r/Utils/ProfileOTA.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <cstdint>
#include <string>

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

const char* kValidManifest = R"({
  "vendor": "Co Print",
  "profile_version": "02.04.00.59",
  "min_app_version": "2.0.0",
  "file_url": "https://example.test/profiles.zip",
  "file_sha256": "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
  "file_size": 3,
  "force": false,
  "changelog": "Quadro start gcode"
})";

std::string write_temp(const std::string& name, const std::string& bytes)
{
    const fs::path path = fs::temp_directory_path() / name;
    boost::nowide::ofstream out(path.string(), std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    return path.string();
}

} // namespace

TEST_CASE("Profile OTA manifest parses required fields", "[ProfileOTA]")
{
    ProfileOtaManifest manifest;
    std::string error;
    REQUIRE(parse_profile_ota_manifest(kValidManifest, manifest, error));
    REQUIRE(manifest.vendor == "Co Print");
    REQUIRE(manifest.profile_version == "02.04.00.59");
    REQUIRE(manifest.min_app_version == "2.0.0");
    REQUIRE(manifest.file_url == "https://example.test/profiles.zip");
    REQUIRE(manifest.file_sha256 == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    REQUIRE(manifest.file_size == 3);
    REQUIRE_FALSE(manifest.force);
    REQUIRE(manifest.changelog == "Quadro start gcode");
}

TEST_CASE("Profile OTA manifest rejects a missing sha256", "[ProfileOTA]")
{
    ProfileOtaManifest manifest;
    std::string error;
    const char* json = R"({
      "vendor": "Co Print",
      "profile_version": "02.04.00.59",
      "min_app_version": "2.0.0",
      "file_url": "https://example.test/profiles.zip",
      "file_size": 3
    })";
    REQUIRE_FALSE(parse_profile_ota_manifest(json, manifest, error));
    REQUIRE_FALSE(error.empty());
}

TEST_CASE("Equal four-part profile version is not an update", "[ProfileOTA]")
{
    ProfileOtaManifest manifest;
    std::string error;
    REQUIRE(parse_profile_ota_manifest(kValidManifest, manifest, error));
    manifest.profile_version = "02.04.00.58";
    REQUIRE(evaluate_profile_ota(manifest, "02.04.00.58", "2.0.0") == ProfileOtaDecision::UpToDate);
}

TEST_CASE("Older four-part profile version is not an update", "[ProfileOTA]")
{
    ProfileOtaManifest manifest;
    std::string error;
    REQUIRE(parse_profile_ota_manifest(kValidManifest, manifest, error));
    manifest.profile_version = "02.04.00.57";
    REQUIRE(evaluate_profile_ota(manifest, "02.04.00.58", "2.0.0") == ProfileOtaDecision::UpToDate);
}

TEST_CASE("Newer four-part profile version is an update", "[ProfileOTA]")
{
    ProfileOtaManifest manifest;
    std::string error;
    REQUIRE(parse_profile_ota_manifest(kValidManifest, manifest, error));
    REQUIRE(evaluate_profile_ota(manifest, "02.04.00.58", "2.0.0") == ProfileOtaDecision::Download);
}

TEST_CASE("min_app_version newer than the app blocks the update", "[ProfileOTA]")
{
    ProfileOtaManifest manifest;
    std::string error;
    REQUIRE(parse_profile_ota_manifest(kValidManifest, manifest, error));
    manifest.min_app_version = "2.0.1";
    REQUIRE(evaluate_profile_ota(manifest, "02.04.00.58", "2.0.0") == ProfileOtaDecision::AppTooOld);
}

TEST_CASE("Profile OTA file match accepts the declared size and sha256", "[ProfileOTA]")
{
    const std::string path = write_temp("coprint_profile_ota_ok.bin", "abc");
    std::string error;
    REQUIRE(profile_ota_sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    REQUIRE(profile_ota_file_matches(path, 3, "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD", error));
    fs::remove(path);
}

TEST_CASE("Profile OTA file match rejects a size mismatch", "[ProfileOTA]")
{
    const std::string path = write_temp("coprint_profile_ota_size.bin", "abc");
    std::string error;
    REQUIRE_FALSE(profile_ota_file_matches(path, 4, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", error));
    REQUIRE_FALSE(error.empty());
    fs::remove(path);
}

TEST_CASE("Profile OTA file match rejects a sha256 mismatch", "[ProfileOTA]")
{
    const std::string path = write_temp("coprint_profile_ota_hash.bin", "abc");
    std::string error;
    REQUIRE_FALSE(profile_ota_file_matches(path, 3, "0000000000000000000000000000000000000000000000000000000000000000", error));
    REQUIRE_FALSE(error.empty());
    fs::remove(path);
}
