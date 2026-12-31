#include <catch2/catch_test_macros.hpp>

#include "slic3r/Utils/UpdateCheck.hpp"

using namespace Slic3r;

namespace {

UpdateCheckRelease rel(const std::string& tag, bool prerelease = false)
{
    UpdateCheckRelease release;
    release.tag_name   = tag;
    release.prerelease = prerelease;
    release.html_url   = "https://example.test/" + tag;
    release.body       = tag;
    return release;
}

} // namespace

TEST_CASE("Equal release is not an update", "[UpdateCheck]")
{
    const UpdateCheckResult result = evaluate_update_check("2.0.0", {rel("v2.0.0")}, false);
    REQUIRE_FALSE(result.has_update);
}

TEST_CASE("Newer patch release is an update", "[UpdateCheck]")
{
    const UpdateCheckResult result = evaluate_update_check("2.0.0", {rel("v2.0.1")}, false);
    REQUIRE(result.has_update);
    REQUIRE(result.version_str == "2.0.1");
}

TEST_CASE("Newer prerelease is reported as a prerelease update", "[UpdateCheck]")
{
    const UpdateCheckResult result = evaluate_update_check("2.0.0", {rel("v2.1.0-beta", true)}, false);
    REQUIRE(result.has_update);
    REQUIRE(result.prerelease);
    REQUIRE(result.version_str == "2.1.0-beta");
}

TEST_CASE("Older release is not an update", "[UpdateCheck]")
{
    const UpdateCheckResult result = evaluate_update_check("2.0.0", {rel("v1.0.0")}, false);
    REQUIRE_FALSE(result.has_update);
}

TEST_CASE("Leading v prefix is ignored", "[UpdateCheck]")
{
    const UpdateCheckResult with_v    = evaluate_update_check("2.0.0", {rel("v2.0.1")}, false);
    const UpdateCheckResult without_v = evaluate_update_check("2.0.0", {rel("2.0.1")}, false);
    REQUIRE(with_v.has_update);
    REQUIRE(without_v.has_update);
    REQUIRE(with_v.version_str == without_v.version_str);
}
