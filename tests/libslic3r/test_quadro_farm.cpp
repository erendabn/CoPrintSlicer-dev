#include <catch2/catch_test_macros.hpp>

#include "libslic3r/QuadroFarm.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <string>

using namespace Slic3r;

static const char* k_printer_cfg = R"CFG(
[printer]
kinematics: cartesian
max_velocity: 500
max_accel: 10000
max_z_velocity: 15

[quadro_parallel_carriage]
min_clearance: 56.25

[carriage carriage_t0]
position_min: 0
position_max: 120
position_endstop: 0

[dual_carriage carriage_t1]
position_min: 60
position_max: 200
position_endstop: 150

[dual_carriage carriage_t2]
position_min: 120
position_max: 260
position_endstop: 210

[dual_carriage carriage_t3]
position_min: 180
position_max: 300
position_endstop: 270

[carriage carriage_y]
position_min: 0
position_max: 300

[carriage carriage_z]
position_min: 0
position_max: 300

[extruder]
nozzle_diameter: 0.4
filament_diameter: 1.75
rotation_distance: 22
max_temp: 300

[extruder1]
nozzle_diameter: 0.4
filament_diameter: 1.75
rotation_distance: 22
max_temp: 300

[extruder2]
nozzle_diameter: 0.4
filament_diameter: 1.75
rotation_distance: 22
max_temp: 300

[extruder3]
nozzle_diameter: 0.4
filament_diameter: 1.75
rotation_distance: 22
max_temp: 300

[fan_generic fan_t0]
[fan_generic fan_t1]
[fan_generic fan_t2]
[fan_generic fan_t3]

[heater_bed]
max_temp: 120

[gcode_macro _PRINT_HOME]
gcode:

[gcode_macro M109]
gcode:

[gcode_macro M190]
gcode:

#*# <---------------------- SAVE_CONFIG ---------------------->
#*# [bed_mesh default]
#*# version: 1
#*# min_x: 0
#*# max_x: 300
#*# min_y: 0
#*# max_y: 300
#*# x_count: 3
#*# y_count: 3
#*# points:
#*#   0, 0, 0
#*#   0, 0, 0
#*#   0, 0, 0
)CFG";

static const char* k_offsets = R"JSON(
{"T0":{"x":0,"y":0,"z":0},"T1":{"x":0.1,"y":0,"z":0},"T2":{"x":0,"y":0.1,"z":0},"T3":{"x":0,"y":0,"z":0.02}}
)JSON";

static QuadroMachineProfile test_profile()
{
    std::map<std::string, std::string> files;
    files["printer.cfg"] = k_printer_cfg;
    files["bed_pin_offsets.json"] = k_offsets;
    return quadro_parse_config_files(files, "");
}

static bool has_code(const std::vector<QuadroFarmError>& errors, const std::string& code)
{
    for (const QuadroFarmError& error : errors) {
        if (error.code == code)
            return true;
    }
    return false;
}

TEST_CASE("Farm Mode accepts one object and rejects a second", "[QuadroFarm]")
{
    REQUIRE(quadro_farm_input_errors(1, 1, false).empty());
    REQUIRE(has_code(quadro_farm_input_errors(0, 0, false), "SLICE_EMPTY"));
    const auto extra_object = quadro_farm_input_errors(2, 2, false);
    REQUIRE(has_code(extra_object, "SLICE_MULTI_OBJECT"));
    const auto extra_instance = quadro_farm_input_errors(1, 2, false);
    REQUIRE(has_code(extra_instance, "SLICE_MULTI_OBJECT"));
    const auto painted = quadro_farm_input_errors(1, 1, true);
    REQUIRE(has_code(painted, "SLICE_UNSUPPORTED_TOOL"));
}

TEST_CASE("Farm Mode rejects a copy count that is not a multiple of 4", "[QuadroFarm]")
{
    const QuadroMachineProfile profile = test_profile();
    REQUIRE(profile.ok);
    QuadroModelFootprint model;
    model.max_x = 10;
    model.max_y = 10;
    const QuadroFarmPlan plan = quadro_plan_farm(profile, model, 6);
    REQUIRE(has_code(plan.errors, "PLAN_COUNT"));
}

TEST_CASE("Farm Mode rejects copies that cannot keep the head clearance", "[QuadroFarm]")
{
    const QuadroMachineProfile profile = test_profile();
    QuadroModelFootprint model;
    model.max_x = 140;
    model.max_y = 10;
    const QuadroFarmPlan plan = quadro_plan_farm(profile, model, 4);
    REQUIRE_FALSE(plan.ok());
    REQUIRE(has_code(plan.errors, "PLAN_DOES_NOT_FIT"));
}

TEST_CASE("Farm Mode rejects a tool offset that is not the zero reference", "[QuadroFarm]")
{
    std::map<std::string, std::string> files;
    files["printer.cfg"] = k_printer_cfg;
    files["bed_pin_offsets.json"] = R"JSON({"T0":{"x":1,"y":0,"z":0},"T1":{"x":0,"y":0,"z":0},"T2":{"x":0,"y":0,"z":0},"T3":{"x":0,"y":0,"z":0}})JSON";
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE_FALSE(profile.ok);
    REQUIRE(has_code(profile.errors, "PROFILE_OFFSETS_REFERENCE"));
}

TEST_CASE("Farm Mode rejects a model that does not fit four copies", "[QuadroFarm]")
{
    const QuadroMachineProfile profile = test_profile();
    QuadroModelFootprint model;
    model.max_x = 200;
    model.max_y = 200;
    const QuadroFarmPlan plan = quadro_plan_farm(profile, model, 4);
    REQUIRE_FALSE(plan.ok());
    REQUIRE(has_code(plan.errors, "PLAN_DOES_NOT_FIT"));
}

TEST_CASE("Farm Mode places four separated copies of a small model", "[QuadroFarm]")
{
    const QuadroMachineProfile profile = test_profile();
    QuadroModelFootprint model;
    model.max_x = 10;
    model.max_y = 10;
    const QuadroFarmPlan plan = quadro_plan_farm(profile, model, 4);
    REQUIRE(plan.ok());
    REQUIRE(plan.slots.size() == 4);
    for (size_t i = 0; i < plan.slots.size(); ++i) {
        for (size_t j = i + 1; j < plan.slots.size(); ++j) {
            const double gap_x = plan.slots[i].x1 <= plan.slots[j].x0 ? plan.slots[j].x0 - plan.slots[i].x1
                                 : (plan.slots[j].x1 <= plan.slots[i].x0 ? plan.slots[i].x0 - plan.slots[j].x1 : -1);
            const double gap_y = plan.slots[i].y1 <= plan.slots[j].y0 ? plan.slots[j].y0 - plan.slots[i].y1
                                 : (plan.slots[j].y1 <= plan.slots[i].y0 ? plan.slots[i].y0 - plan.slots[j].y1 : -1);
            const bool apart = gap_x >= 2.0 - 1e-6 || gap_y >= 2.0 - 1e-6;
            REQUIRE(apart);
        }
    }
    REQUIRE(plan.sync_pitch >= profile.min_clearance);
}

TEST_CASE("Farm Mode rewrites a single-tool slice into four-head motion", "[QuadroFarm]")
{
    const QuadroMachineProfile profile = test_profile();
    QuadroModelFootprint model;
    model.max_x = 10;
    model.max_y = 10;
    QuadroFarmJob job;
    job.mode = QuadroProductionMode::Farm;
    job.profile = profile;
    job.footprint = model;
    job.plan = quadro_plan_farm(profile, model, 4);
    REQUIRE(job.plan.ok());
    quadro_farm_set_job(job);

    const std::string gcode =
        "; printing object Cube id:1 copy 0\n; stop printing object Cube id:1 copy 0\n"
        ";LAYER_CHANGE\n;Z:0.2\nG1 X1 Y1 E0.1 F1200\nG1 X2 Y1 E0.1\n"
        "; printing object Cube id:1 copy 0\n; stop printing object Cube id:1 copy 0\n"
        ";LAYER_CHANGE\n;Z:0.4\nG1 X1 Y1 E0.1 F1200\nG1 X2 Y1 E0.1\n";
    const std::string path = "quadro_farm_test.gcode";
    {
        std::ofstream out(path);
        out << gcode;
    }
    std::string error;
    REQUIRE(quadro_rewrite_farm_file(path, "farm", 4, error));
    std::ifstream in(path);
    std::string written((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE(written.find("QUADRO_PARALLEL_MOVE") != std::string::npos);
    REQUIRE(written.find("MODE=COPY") != std::string::npos);
    REQUIRE(written.find("BED_MESH_CLEAR") != std::string::npos);
    std::remove(path.c_str());
}

TEST_CASE("Farm Mode rejects a slice that labels two objects", "[QuadroFarm]")
{
    const QuadroMachineProfile profile = test_profile();
    QuadroModelFootprint model;
    model.max_x = 10;
    model.max_y = 10;
    QuadroFarmJob job;
    job.mode = QuadroProductionMode::Farm;
    job.profile = profile;
    job.footprint = model;
    job.plan = quadro_plan_farm(profile, model, 4);
    quadro_farm_set_job(job);

    const std::string path = "quadro_farm_two_objects.gcode";
    {
        std::ofstream out(path);
        out << "; printing object A id:1 copy 0\n; stop printing object A id:1 copy 0\n"
               ";LAYER_CHANGE\n;Z:0.2\nG1 X1 Y1 E0.1\n"
               "; printing object B id:2 copy 0\n"
               ";LAYER_CHANGE\n;Z:0.4\nG1 X1 Y1 E0.1\n";
    }
    std::string error;
    REQUIRE_FALSE(quadro_rewrite_farm_file(path, "farm", 4, error));
    REQUIRE(error.find("more than one object") != std::string::npos);
    std::remove(path.c_str());
}
