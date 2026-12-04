#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "libslic3r/PresetBundle.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

TEST_CASE("process profile name yields its layer height", "[CoPrint][Adapt]")
{
    const auto fine = layer_height_mm_from_profile_name("0.12mm Fine @BBL A1");
    REQUIRE(fine.has_value());
    CHECK_THAT(*fine, WithinAbs(0.12, 1e-6));

    const auto strength = layer_height_mm_from_profile_name("0.20mm Strength @CP Quadro");
    REQUIRE(strength.has_value());
    CHECK_THAT(*strength, WithinAbs(0.20, 1e-6));

    CHECK_FALSE(layer_height_mm_from_profile_name("fdm_process_common").has_value());
    CHECK_FALSE(layer_height_mm_from_profile_name("not a profile").has_value());
}

TEST_CASE("kinematic keys are dropped from a foreign process diff", "[CoPrint][Adapt]")
{
    CHECK(is_coprint_kinematic_key("outer_wall_speed"));
    CHECK(is_coprint_kinematic_key("travel_speed"));
    CHECK(is_coprint_kinematic_key("default_acceleration"));
    CHECK(is_coprint_kinematic_key("machine_max_acceleration_x"));
    CHECK(is_coprint_kinematic_key("jerk"));
    CHECK_FALSE(is_coprint_kinematic_key("sparse_infill_density"));
    CHECK_FALSE(is_coprint_kinematic_key("sparse_infill_pattern"));
    CHECK_FALSE(is_coprint_kinematic_key("wall_loops"));
    CHECK_FALSE(is_coprint_kinematic_key("layer_height"));
}

TEST_CASE("Co Print process pick prefers the same layer height", "[CoPrint][Adapt]")
{
    const std::vector<std::pair<std::string, double>> quadro_04 = {
        {"0.08mm Extra Fine @CP Quadro", 0.08},
        {"0.08mm High Quality @CP Quadro", 0.08},
        {"0.12mm Fine @CP Quadro", 0.12},
        {"0.12mm High Quality @CP Quadro", 0.12},
        {"0.16mm High Quality @CP Quadro", 0.16},
        {"0.16mm Optimal @CP Quadro", 0.16},
        {"0.20mm Standard @CP Quadro", 0.20},
        {"0.24mm Draft @CP Quadro", 0.24},
    };

    CHECK(pick_coprint_process_name(quadro_04, 0.12) == "0.12mm Fine @CP Quadro");
    CHECK(pick_coprint_process_name(quadro_04, 0.15) == "0.16mm Optimal @CP Quadro");
    CHECK(pick_coprint_process_name(quadro_04, 0.10) == "0.12mm Fine @CP Quadro");
    CHECK(pick_coprint_process_name({}, 0.12).empty());
}
