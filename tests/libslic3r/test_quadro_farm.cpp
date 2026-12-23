#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "libslic3r/QuadroFarm.hpp"
#include "libslic3r/QuadroCalibCache.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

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
    REQUIRE(quadro_farm_input_errors(2, 2, false).empty());
    REQUIRE(quadro_farm_input_errors(4, 4, false).empty());
    REQUIRE(quadro_farm_input_errors(5, 5, false).empty());
    REQUIRE(quadro_farm_input_errors(1, 2, false).empty());
    REQUIRE(has_code(quadro_farm_input_errors(0, 0, false), "SLICE_EMPTY"));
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

static std::string read_all(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

static std::string farm_studio_root();
static int farm_run(const std::string& command);

TEST_CASE("Farm Mode matches the Studio generator on a sloped mesh", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);
    REQUIRE(profile.mesh.algo == "bicubic");
    REQUIRE(profile.offsets[1].x != 0);
    REQUIRE(profile.offsets[1].y != 0);
    REQUIRE(profile.offsets[1].z != 0);

    // Byte equality with Studio is required when the slice sets pressure advance.
    // The PA-less case is a deliberate deviation and is checked separately.
    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_farm_generate_gcode(dir + "/cube_input_pa.gcode", profile, 4, gcode, error, &plan));
    REQUIRE(plan.foundation_layers == 5);
    const std::string golden = read_all(dir + "/slope_count4_pa.gcode");
    REQUIRE(gcode == golden);
    REQUIRE(gcode.find("foundation_layers=5") != std::string::npos);
    REQUIRE(gcode.find("SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.04") != std::string::npos);
}

TEST_CASE("Farm Mode accepts enable_arc_fitting disabled", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);

    const std::string disabled = read_all(dir + "/cube_input_arc_disabled.gcode");
    REQUIRE(disabled.find("; enable_arc_fitting = disabled\n") != std::string::npos);
    REQUIRE(disabled.find("; enable_arc_fitting = 0\n") == std::string::npos);

    std::string gcode, error;
    REQUIRE(quadro_farm_generate_gcode(dir + "/cube_input_arc_disabled.gcode", profile, 4, gcode, error, nullptr));
    REQUIRE(error.empty());
    REQUIRE_FALSE(gcode.empty());

    // The Studio reference still requires the legacy text "0". Compare against a
    // copy of the PA input whose only change is that one line, so this check
    // stays a byte match with Studio.
    const std::string disabled_pa = read_all(dir + "/cube_input_arc_disabled_pa.gcode");
    std::string zero = disabled_pa;
    const std::string from = "; enable_arc_fitting = disabled\n";
    const std::string to = "; enable_arc_fitting = 0\n";
    const auto at = zero.find(from);
    REQUIRE(at != std::string::npos);
    zero.replace(at, from.size(), to);
    REQUIRE(zero == read_all(dir + "/cube_input_pa.gcode"));

    const std::string copy_path = "quadro_farm_arc_zero_copy.gcode";
    {
        std::ofstream out(copy_path, std::ios::binary);
        out << zero;
    }
    std::string zero_gcode, zero_error;
    REQUIRE(quadro_farm_generate_gcode(copy_path, profile, 4, zero_gcode, zero_error, nullptr));
    std::remove(copy_path.c_str());
    REQUIRE(zero_gcode == read_all(dir + "/slope_count4_pa.gcode"));
}

TEST_CASE("Farm Mode chooses the smallest foundation that covers the head difference", "[QuadroFarm]")
{
    std::string error;
    REQUIRE(quadro_farm_foundation_layers(0.0, 0.2, 0.4, 20, error) == 3);
    REQUIRE(error.empty());
    REQUIRE(quadro_farm_foundation_layers(0.75, 0.2, 0.4, 20, error) == 5);
    REQUIRE(quadro_farm_foundation_layers(1.03, 0.2, 0.4, 20, error) == 7);
    REQUIRE(quadro_farm_foundation_layers(1.30, 0.2, 0.4, 20, error) == 8);
    REQUIRE(error.empty());
    REQUIRE(quadro_farm_foundation_layers(1.50, 0.2, 0.4, 20, error) > k_quadro_farm_foundation_max);
    REQUIRE(error.find("Head difference") != std::string::npos);
    REQUIRE(error.find("not suitable") == std::string::npos);
    REQUIRE(quadro_farm_foundation_layers(0.0, 0.30, 0.4, 20, error) == 0);
    REQUIRE(error.find("not suitable") != std::string::npos);
    REQUIRE(quadro_farm_foundation_layers(1.30, 0.2, 0.4, 8, error) == 8);
    REQUIRE(error.find("needs at least 9 layers") != std::string::npos);
}

TEST_CASE("Farm Mode preview uses three foundation layers on a flat mesh", "[QuadroFarm]")
{
    const QuadroMachineProfile profile = test_profile();
    REQUIRE(profile.ok);
    QuadroModelFootprint model;
    model.max_x = 10;
    model.max_y = 10;
    const QuadroFarmPlan plan = quadro_farm_preview_plan(profile, model, 4, 0.2, 0.2, 0.4, 4.0, "0x0,300x0,300x300,0x300");
    REQUIRE(plan.errors.empty());
    REQUIRE(plan.foundation_layers == 3);
    REQUIRE(plan.head_delta < 0.05);
}

TEST_CASE("Farm Mode rejects a layer height the foundation cannot print", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);
    std::string slice = read_all(dir + "/cube_input.gcode");
    const auto at = slice.find("; layer_height = 0.2\n");
    REQUIRE(at != std::string::npos);
    slice.replace(at, std::string("; layer_height = 0.2\n").size(), "; layer_height = 0.30\n");
    const std::string path = "quadro_farm_layer_03.gcode";
    {
        std::ofstream out(path, std::ios::binary);
        out << slice;
    }
    std::string gcode, error;
    REQUIRE_FALSE(quadro_farm_generate_gcode(path, profile, 4, gcode, error, nullptr));
    std::remove(path.c_str());
    REQUIRE(gcode.empty());
    REQUIRE(error.find("not suitable") != std::string::npos);
}

TEST_CASE("Farm Mode does not raise the foundation when the copies do not fit", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);
    std::string slice = read_all(dir + "/cube_input.gcode");
    for (const char* from : {"X10", "X30", "Y10", "Y30"}) {
        std::string::size_type at = 0;
        const std::string token = from;
        const std::string repl = token[0] == 'X' ? (token == "X10" ? "X10" : "X220") : (token == "Y10" ? "Y10" : "Y220");
        while ((at = slice.find(token, at)) != std::string::npos) {
            slice.replace(at, token.size(), repl);
            at += repl.size();
        }
    }
    const std::string path = "quadro_farm_too_big.gcode";
    {
        std::ofstream out(path, std::ios::binary);
        out << slice;
    }
    std::string gcode, error;
    REQUIRE_FALSE(quadro_farm_generate_gcode(path, profile, 4, gcode, error, nullptr));
    std::remove(path.c_str());
    REQUIRE(error.find("do not fit") != std::string::npos);
    REQUIRE(error.find("foundation thickness") == std::string::npos);
}

TEST_CASE("Farm Mode matches the Studio generator for 3 and 7 foundation layers", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    auto load = [&](const std::string& profile_dir) {
        std::map<std::string, std::string> files;
        files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
        files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
        return quadro_parse_config_files(files, "");
    };
    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_farm_generate_gcode(dir + "/cube_input_pa.gcode", load(std::string(TEST_DATA_DIR) + "/quadro_farm_flat"), 4, gcode, error, &plan));
    REQUIRE(plan.foundation_layers == 3);
    REQUIRE(gcode == read_all(dir + "/flat_count4_f3_pa.gcode"));
    REQUIRE(gcode.find("foundation_layers=3") != std::string::npos);

    REQUIRE(quadro_farm_generate_gcode(dir + "/cube_input_8_pa.gcode", load(std::string(TEST_DATA_DIR) + "/quadro_farm_steep"), 4, gcode, error, &plan));
    REQUIRE(plan.foundation_layers == 7);
    REQUIRE(gcode == read_all(dir + "/steep_count4_f7_pa.gcode"));
    REQUIRE(gcode.find("foundation_layers=7") != std::string::npos);
}

TEST_CASE("Farm Mode matches Studio for 8 foundation layers", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm_f8";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);

    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_farm_generate_gcode(dir + "/cube_input_9_pa.gcode", profile, 4, gcode, error, &plan));
    REQUIRE(plan.foundation_layers == 8);
    REQUIRE(gcode.find("foundation_layers=8") != std::string::npos);

    const std::string studio = farm_studio_root();
    REQUIRE(boost::filesystem::exists(studio + "/cli.py"));
    const boost::filesystem::path out_dir = boost::filesystem::temp_directory_path() / "quadro_farm_f8";
    boost::filesystem::create_directories(out_dir);
    const std::string cpp_path = (out_dir / "cpp.gcode").string();
    const std::string py_path = (out_dir / "py.gcode").string();
    const std::string report = (out_dir / "verify.json").string();
    {
        std::ofstream out(cpp_path, std::ios::binary);
        out << gcode;
    }
    const std::string python_path = boost::filesystem::path(studio).parent_path().string();
    const std::string generate = "PYTHONPATH=\"" + python_path + "\" python3 -m quadro_studio generate --slice \"" +
        dir + "/cube_input_9_pa.gcode\" --profile \"" + profile_dir +
        "\" --count 4 --preset auto --foundation-layers 8 --out \"" + py_path + "\"";
    REQUIRE(farm_run(generate) == 0);
    REQUIRE(read_all(cpp_path) == read_all(py_path));
    const std::string verify = "PYTHONPATH=\"" + python_path + "\" python3 -m quadro_studio verify --slice \"" +
        dir + "/cube_input_9_pa.gcode\" --profile \"" + profile_dir + "\" --gcode \"" + cpp_path +
        "\" --count 4 --foundation-layers 8 --out \"" + report + "\"";
    REQUIRE(farm_run(verify) == 0);
    REQUIRE(read_all(report).find("\"error_count\": 0") != std::string::npos);
}

TEST_CASE("Farm Mode reports the copies that still fit when 8 foundation layers are not enough", "[QuadroFarm]")
{
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm_over";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);
    QuadroModelFootprint model;
    model.min_x = 10;
    model.min_y = 10;
    model.max_x = 30;
    model.max_y = 30;
    const QuadroFarmPlan wide = quadro_farm_preview_plan(profile, model, 28, 0.2, 0.2, 0.4, 4.0, "0x0,300x0,300x300,0x300");
    REQUIRE(has_code(wide.errors, "PLAN_FOUNDATION_RANGE"));
    REQUIRE(wide.errors.front().message.find("Head difference") != std::string::npos);
    REQUIRE(wide.errors.front().message.find("not suitable") == std::string::npos);
    REQUIRE(wide.foundation_fit_count >= 4);
    REQUIRE(wide.foundation_fit_count < 28);
    REQUIRE(wide.foundation_fit_count % 4 == 0);
    REQUIRE(wide.count == 28);
    const QuadroFarmPlan fitted = quadro_farm_preview_plan(profile, model, wide.foundation_fit_count, 0.2, 0.2, 0.4, 4.0,
                                                           "0x0,300x0,300x300,0x300");
    REQUIRE(fitted.errors.empty());
    REQUIRE(fitted.count == wide.foundation_fit_count);
}

TEST_CASE("Farm Mode rejects a model shorter than the foundation", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm_f8";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);
    std::string gcode, error;
    REQUIRE_FALSE(quadro_farm_generate_gcode(dir + "/cube_input_8_pa.gcode", profile, 4, gcode, error, nullptr));
    REQUIRE(error.find("needs at least 9 layers") != std::string::npos);
}

// Studio writes SET_PRESSURE_ADVANCE ADVANCE=0 for every head when the slice
// sets no pressure advance. Farm leaves the printer's per-head values in place
// instead: the four commands are omitted and the header records that choice.
// No other line may differ from the Studio output for the same slice.
static std::string farm_output_without_file_pa(const std::string& reference)
{
    const std::string mesh = "; bed mesh embedded in Z (runtime mesh cleared; restored at end). Do not enable runtime bed mesh.";
    const std::string comment = "; pressure advance: printer per-head values (not set by file)";
    std::istringstream in(reference);
    std::ostringstream out;
    std::string line;
    int dropped = 0;
    bool commented = false;
    while (std::getline(in, line)) {
        if (line.rfind("SET_PRESSURE_ADVANCE ", 0) == 0) {
            ++dropped;
            continue;
        }
        out << line << '\n';
        if (line == mesh) {
            out << comment << '\n';
            commented = true;
        }
    }
    REQUIRE(dropped == 4);
    REQUIRE(commented);
    return out.str();
}

TEST_CASE("Farm Mode keeps printer pressure advance when the slice sets none", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    auto load = [&](const std::string& profile_dir) {
        std::map<std::string, std::string> files;
        files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
        files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
        return quadro_parse_config_files(files, "");
    };

    struct Case {
        const char* slice;
        std::string profile_dir;
        const char* reference;
    };
    const Case cases[] = {
        {"cube_input.gcode", dir, "slope_count4.gcode"},
        {"cube_input.gcode", std::string(TEST_DATA_DIR) + "/quadro_farm_flat", "flat_count4_f3.gcode"},
        {"cube_input_8.gcode", std::string(TEST_DATA_DIR) + "/quadro_farm_steep", "steep_count4_f7.gcode"},
    };
    for (const Case& item : cases) {
        const std::string slice = read_all(dir + "/" + item.slice);
        REQUIRE(slice.find("SET_PRESSURE_ADVANCE") == std::string::npos);
        std::string gcode, error;
        REQUIRE(quadro_farm_generate_gcode(dir + "/" + item.slice, load(item.profile_dir), 4, gcode, error, nullptr));
        REQUIRE(gcode.find("SET_PRESSURE_ADVANCE") == std::string::npos);
        REQUIRE(gcode.find("; pressure advance: printer per-head values (not set by file)") != std::string::npos);
        REQUIRE(gcode == farm_output_without_file_pa(read_all(dir + "/" + item.reference)));
    }
}

TEST_CASE("Farm Mode preview stats come from the Farm G-code", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    const std::string path = dir + "/flat_count4_f3.gcode";
    const std::string gcode = read_all(path);
    REQUIRE(gcode.find("===== COPY MODE") != std::string::npos);

    double written_e = 0;
    bool relative_e = true;
    double e_position = 0;
    std::istringstream lines(gcode);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("M82", 0) == 0)
            relative_e = false;
        if (line.rfind("M83", 0) == 0)
            relative_e = true;
        if (line.rfind("G0", 0) != 0 && line.rfind("G1", 0) != 0)
            continue;
        const size_t e_at = line.find(" E");
        if (e_at == std::string::npos)
            continue;
        if (line.find('X') == std::string::npos && line.find('Y') == std::string::npos)
            continue;
        const double e = std::atof(line.c_str() + e_at + 2);
        const double delta = relative_e ? e : e - e_position;
        e_position = relative_e ? e_position + e : e;
        if (delta > 0)
            written_e += delta;
    }
    REQUIRE(written_e > 0);

    std::map<std::string, std::string> files;
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm_flat";
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);

    FullPrintConfig config;
    config.filament_diameter.values = {1.75, 1.75, 1.75, 1.75};
    config.nozzle_diameter.values = {0.4, 0.4, 0.4, 0.4};
    GCodeProcessorResult result;
    result.filament_diameters = {1.75f, 1.75f, 1.75f, 1.75f};
    result.filament_densities = {1.24f, 1.24f, 1.24f, 1.24f};
    REQUIRE(quadro_farm_apply_gcode_estimate(path, config, profile, result));

    double total_mm = 0;
    for (int tool = 0; tool < 4; ++tool) {
        const auto found = result.print_statistics.model_volumes_per_extruder.find(size_t(tool));
        REQUIRE(found != result.print_statistics.model_volumes_per_extruder.end());
        REQUIRE(found->second > 0);
        const double radius = 0.5 * 1.75;
        total_mm += found->second / (M_PI * radius * radius);
    }
    // Foundation prints each head on its own. COPY writes one E stream and
    // each of the four heads extrudes that length, so the preview total is
    // larger than the single stream written in the file.
    REQUIRE(total_mm > written_e);
    REQUIRE(result.print_statistics.modes[0].time > 0.f);
}

TEST_CASE("Farm Mode rejects a slice that labels two objects", "[QuadroFarm]")
{
    const QuadroMachineProfile profile = test_profile();
    REQUIRE(profile.ok);
    QuadroFarmJob job;
    job.mode = QuadroProductionMode::Farm;
    job.profile = profile;
    quadro_farm_set_job(job);

    const std::string path = "quadro_farm_two_objects.gcode";
    {
        std::ofstream out(path);
        out << "; generated by CoPrintSlicer\n; EXECUTABLE_BLOCK_START\n"
               "; printing object A\n;LAYER_CHANGE\n;Z:0.2\nG1 X1 Y1 E0.1\n";
    }
    std::string error;
    REQUIRE_FALSE(quadro_rewrite_farm_file(path, "farm", 4, error));
    REQUIRE_FALSE(error.empty());
    std::remove(path.c_str());
}

static Model farm_plate_models(int count)
{
    Model model;
    for (int i = 0; i < count; ++i) {
        ModelObject* object = model.add_object();
        object->name = "cube" + std::to_string(i + 1);
        object->add_volume(make_cube(10, 10, 10));
        object->add_instance();
        object->instances.front()->set_offset(Vec3d(40, 20.0 + 30.0 * i, 0));
    }
    return model;
}

static QuadroFarmUnitRequest farm_unit_request(int rows, const QuadroMachineProfile* profile)
{
    QuadroFarmUnitRequest request;
    for (int i = 0; i < rows; ++i) {
        request.object_indices.push_back(size_t(i));
        request.instance_indices.push_back(0);
    }
    request.column_x = 150;
    request.min_gap = 2;
    request.head_x_span = 200;
    request.bed_y_span = 300;
    request.profile = profile;
    request.printable_area = "0x0,300x0,300x300,0x300";
    return request;
}

static std::string farm_model_stamp(const Model& model)
{
    std::ostringstream out;
    out << model.objects.size();
    for (const ModelObject* object : model.objects) {
        out << "|" << object->name << "|" << object->volumes.size() << "|" << object->instances.size();
        if (!object->instances.empty()) {
            const Vec3d offset = object->instances.front()->get_offset();
            out << "|" << offset.x() << "," << offset.y() << "," << offset.z();
        }
        if (object->config.has("layer_height"))
            out << "|lh=" << object->config.opt_serialize("layer_height");
    }
    return out.str();
}

static DynamicPrintConfig farm_slice_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"gcode_flavor", "klipper"},
        {"use_relative_e_distances", "1"},
        {"enable_arc_fitting", "disabled"},
        {"print_sequence", "by layer"},
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"nozzle_diameter", "0.4"},
        {"filament_diameter", "1.75"},
        {"printable_area", "0x0,300x0,300x300,0x300"},
        {"quadro_production_mode", "normal"},
        {"quadro_farm_count", "4"},
        {"skirt_loops", "0"},
        {"brim_width", "0"},
        {"machine_start_gcode", "start_print EXTRUDER=0 EXTRUDER_TEMP=220 BED_TEMP=60 EXT0_TEMP=220"},
        {"machine_end_gcode", "end_print"},
        {"before_layer_change_gcode", ""},
        {"layer_change_gcode", ""},
        {"retraction_length", "0.8"},
        {"curr_bed_type", "High Temp Plate"},
        {"hot_plate_temp", "60"},
        {"hot_plate_temp_initial_layer", "60"},
        {"cool_plate_temp", "60"},
        {"cool_plate_temp_initial_layer", "60"},
        {"nozzle_temperature", "220"},
        {"nozzle_temperature_initial_layer", "220"},
        {"enable_pressure_advance", "1"},
        {"pressure_advance", "0.04"}
    });
    return config;
}

static std::string farm_studio_root()
{
    if (const char* env = std::getenv("QUADRO_STUDIO"))
        return env;
    if (boost::filesystem::exists("/tmp/quadro_studio/cli.py") || boost::filesystem::exists("/tmp/quadro_studio/__main__.py"))
        return "/tmp/quadro_studio";
    return "/tmp/qps_c6f8845";
}

static int farm_run(const std::string& command)
{
    return std::system(command.c_str());
}

static void farm_require_studio_match(const Model& slice_model, DynamicPrintConfig& config, const QuadroMachineProfile& profile,
                                      const std::string& profile_dir, const std::string& studio, const std::string& tag,
                                      int copies = 4)
{
    Print print;
    print.apply(slice_model, config);
    print.process();
    const boost::filesystem::path dir = boost::filesystem::temp_directory_path() / ("quadro_farm_unit_" + tag);
    boost::filesystem::create_directories(dir);
    const std::string slice_path = (dir / "slice.gcode").string();
    print.export_gcode(slice_path, nullptr, nullptr);
    {
        std::string slice = read_all(slice_path);
        const std::string from = "; enable_arc_fitting = disabled\n";
        const std::string to = "; enable_arc_fitting = 0\n";
        const size_t at = slice.find(from);
        REQUIRE(at != std::string::npos);
        slice.replace(at, from.size(), to);
        const std::string cruise = " MINIMUM_CRUISE_RATIO=0.5";
        for (size_t pos = 0; (pos = slice.find(cruise, pos)) != std::string::npos; )
            slice.erase(pos, cruise.size());
        std::ofstream out(slice_path, std::ios::binary | std::ios::trunc);
        out << slice;
    }

    QuadroFarmPlan plan;
    std::string gcode, error;
    REQUIRE(quadro_farm_generate_gcode(slice_path, profile, copies, gcode, error, &plan));
    REQUIRE(plan.foundation_layers >= 3);
    const std::string cpp_path = (dir / "cpp.gcode").string();
    {
        std::ofstream out(cpp_path, std::ios::binary);
        out << gcode;
    }
    const std::string py_path = (dir / "py.gcode").string();
    const std::string report = (dir / "verify.json").string();
    const std::string python_path = boost::filesystem::path(studio).parent_path().string();
    const std::string generate = "PYTHONPATH=\"" + python_path + "\" python3 -m quadro_studio generate --slice \"" + slice_path +
        "\" --profile \"" + profile_dir + "\" --count " + std::to_string(copies) + " --preset auto --foundation-layers " + std::to_string(plan.foundation_layers) +
        " --out \"" + py_path + "\"";
    REQUIRE(farm_run(generate) == 0);
    REQUIRE(read_all(cpp_path) == read_all(py_path));
    const std::string verify = "PYTHONPATH=\"" + python_path + "\" python3 -m quadro_studio verify --slice \"" + slice_path +
        "\" --profile \"" + profile_dir + "\" --gcode \"" + cpp_path + "\" --count " + std::to_string(copies) + " --foundation-layers " +
        std::to_string(plan.foundation_layers) + " --out \"" + report + "\"";
    REQUIRE(farm_run(verify) == 0);
    REQUIRE(read_all(report).find("\"error_count\": 0") != std::string::npos);
}

TEST_CASE("Farm unit keeps the user Model unchanged", "[QuadroFarm]")
{
    Model source = farm_plate_models(3);
    const std::string before = farm_model_stamp(source);
    QuadroFarmUnitRequest request;
    request.object_indices = {0, 1, 2};
    request.column_x = 150;
    request.min_gap = 2;
    Model slice_model;
    QuadroFarmUnit unit;
    REQUIRE(quadro_farm_build_unit(source, request, slice_model, unit));
    REQUIRE(unit.merged);
    REQUIRE(farm_model_stamp(source) == before);
    REQUIRE(source.objects.size() == 3);
    REQUIRE(slice_model.objects.size() == 1);
}

TEST_CASE("Farm unit apply stays unchanged until a model moves", "[QuadroFarm]")
{
    Model source = farm_plate_models(2);
    QuadroFarmUnitRequest request;
    request.object_indices = {0, 1};
    request.column_x = 150;
    request.min_gap = 2;
    request.head_x_span = 200;
    request.bed_y_span = 300;
    DynamicPrintConfig config = farm_slice_config();
    request.print_config = &config;

    Model slice_model;
    QuadroFarmUnit unit;
    std::string cached_key;
    REQUIRE(quadro_farm_cached_unit(source, request, slice_model, unit, cached_key));
    REQUIRE(unit.merged);
    const ObjectID unit_id = slice_model.objects.front()->id();

    Print print;
    REQUIRE(print.apply(slice_model, config) != PrintBase::APPLY_STATUS_UNCHANGED);
    print.process();

    REQUIRE(quadro_farm_cached_unit(source, request, slice_model, unit, cached_key));
    REQUIRE(slice_model.objects.front()->id() == unit_id);
    REQUIRE(print.apply(slice_model, config) == PrintBase::APPLY_STATUS_UNCHANGED);

    source.objects[0]->instances.front()->set_offset(Vec3d(40, 21, 0));
    REQUIRE(quadro_farm_cached_unit(source, request, slice_model, unit, cached_key));
    REQUIRE(slice_model.objects.front()->id() != unit_id);
    REQUIRE(print.apply(slice_model, config) == PrintBase::APPLY_STATUS_INVALIDATED);
}

TEST_CASE("Farm unit keeps matching height ranges and rejects a range the other model does not share", "[QuadroFarm]")
{
    QuadroFarmUnitRequest request;
    request.object_indices = {0, 1};
    request.column_x = 150;
    request.min_gap = 2;
    Model slice_model;
    QuadroFarmUnit unit;

    Model shared = farm_plate_models(2);
    shared.objects[0]->layer_config_ranges[{0.0, 2.0}].set("layer_height", 0.12);
    shared.objects[1]->layer_config_ranges[{0.0, 2.0}].set("layer_height", 0.12);
    REQUIRE(quadro_farm_build_unit(shared, request, slice_model, unit));
    REQUIRE(unit.merged);
    REQUIRE(slice_model.objects.front()->layer_config_ranges.size() == 1);
    const auto kept = slice_model.objects.front()->layer_config_ranges.find({0.0, 2.0});
    REQUIRE(kept != slice_model.objects.front()->layer_config_ranges.end());
    REQUIRE(kept->second.has("layer_height"));
    REQUIRE(kept->second.opt_serialize("layer_height") == "0.12");

    Model partial = farm_plate_models(2);
    partial.objects[0]->layer_config_ranges[{0.0, 2.0}].set("layer_height", 0.12);
    REQUIRE_FALSE(quadro_farm_build_unit(partial, request, slice_model, unit));
    REQUIRE(has_code(unit.errors, "SLICE_UNIT_SETTING"));
    REQUIRE(unit.errors.front().message.find("cube1") != std::string::npos);
    REQUIRE(unit.errors.front().message.find("cube2") != std::string::npos);
    REQUIRE(unit.errors.front().message.find("height range") != std::string::npos);
}

TEST_CASE("Farm unit rebuilds when support paint changes", "[QuadroFarm]")
{
    Model source = farm_plate_models(2);
    QuadroFarmUnitRequest request;
    request.object_indices = {0, 1};
    request.column_x = 150;
    request.min_gap = 2;
    Model slice_model;
    QuadroFarmUnit unit;
    std::string cached_key;
    REQUIRE(quadro_farm_cached_unit(source, request, slice_model, unit, cached_key));
    const ObjectID unit_id = slice_model.objects.front()->id();
    const std::string key_before = cached_key;

    ModelVolume* volume = source.objects[0]->volumes.front();
    TriangleSelector selector(volume->mesh());
    selector.set_facet(0, EnforcerBlockerType::ENFORCER);
    REQUIRE(volume->supported_facets.set(selector));
    REQUIRE(volume->is_fdm_support_painted());

    REQUIRE(quadro_farm_unit_key(source, request) != key_before);
    REQUIRE(quadro_farm_cached_unit(source, request, slice_model, unit, cached_key));
    REQUIRE(slice_model.objects.front()->id() != unit_id);
    REQUIRE(slice_model.objects.front()->volumes.front()->is_fdm_support_painted());
}

TEST_CASE("Farm unit rejects five models and a different layer height", "[QuadroFarm]")
{
    Model five = farm_plate_models(5);
    QuadroFarmUnitRequest request;
    request.object_indices = {0, 1, 2, 3, 4};
    request.instance_indices = {0, 0, 0, 0, 0};
    request.column_x = 150;
    Model slice_model;
    QuadroFarmUnit unit;
    REQUIRE(quadro_farm_build_unit(five, request, slice_model, unit));
    REQUIRE(unit.merged);
    REQUIRE(unit.model_count == 5);

    Model two = farm_plate_models(2);
    two.objects[1]->config.set_key_value("layer_height", new ConfigOptionFloat(0.28));
    request.object_indices = {0, 1};
    request.instance_indices = {0, 0};
    REQUIRE_FALSE(quadro_farm_build_unit(two, request, slice_model, unit));
    REQUIRE(has_code(unit.errors, "SLICE_UNIT_SETTING"));
    REQUIRE(unit.errors.front().message.find("layer_height") != std::string::npos);
    REQUIRE(unit.errors.front().message.find("cube2") != std::string::npos);
}

TEST_CASE("Farm unit slices 2 3 and 4 models to the Studio reference", "[QuadroFarm]")
{
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);
    const std::string studio = farm_studio_root();
    REQUIRE(boost::filesystem::exists(studio));

    for (int count : {2, 3, 4, 6, 10}) {
        Model source = farm_plate_models(count);
        const std::string before = farm_model_stamp(source);
        QuadroFarmUnitRequest request = farm_unit_request(count, &profile);
        DynamicPrintConfig config = farm_slice_config();
        request.print_config = &config;
        Model slice_model;
        QuadroFarmUnit unit;
        REQUIRE(quadro_farm_build_unit(source, request, slice_model, unit));
        REQUIRE(unit.merged);
        REQUIRE(farm_model_stamp(source) == before);
        REQUIRE(slice_model.objects.size() == 1);
        REQUIRE(slice_model.objects.front()->volumes.size() == size_t(count));

        auto world_min_y = [](const ModelVolume* volume) {
            const BoundingBoxf3 local = volume->mesh().bounding_box();
            const Transform3d matrix = volume->get_matrix();
            double min_y = 1e9;
            for (int corner = 0; corner < 8; ++corner) {
                const Vec3d point((corner & 1) ? local.max.x() : local.min.x(),
                                  (corner & 2) ? local.max.y() : local.min.y(),
                                  (corner & 4) ? local.max.z() : local.min.z());
                min_y = std::min(min_y, (matrix * point).y());
            }
            return min_y;
        };
        REQUIRE(world_min_y(slice_model.objects.front()->volumes.front()) <
                world_min_y(slice_model.objects.front()->volumes.back()));

        farm_require_studio_match(slice_model, config, profile, profile_dir, studio, std::to_string(count));
    }
}

TEST_CASE("Farm unit slices five copies of one model to the Studio reference", "[QuadroFarm]")
{
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);
    const std::string studio = farm_studio_root();
    REQUIRE(boost::filesystem::exists(studio));

    Model source;
    ModelObject* object = source.add_object();
    object->name = "cube";
    object->add_volume(make_cube(10, 10, 10));
    for (int i = 0; i < 5; ++i) {
        object->add_instance();
        object->instances.back()->set_offset(Vec3d(40, 20.0 + 30.0 * i, 0));
    }
    const std::string before = farm_model_stamp(source);
    QuadroFarmUnitRequest request;
    for (int i = 0; i < 5; ++i) {
        request.object_indices.push_back(0);
        request.instance_indices.push_back(size_t(i));
    }
    request.column_x = 150;
    request.min_gap = 2;
    request.head_x_span = 200;
    request.bed_y_span = 300;
    request.profile = &profile;
    request.printable_area = "0x0,300x0,300x300,0x300";
    DynamicPrintConfig config = farm_slice_config();
    request.print_config = &config;
    Model slice_model;
    QuadroFarmUnit unit;
    REQUIRE(quadro_farm_build_unit(source, request, slice_model, unit));
    REQUIRE(unit.merged);
    REQUIRE(unit.model_count == 5);
    REQUIRE(farm_model_stamp(source) == before);
    REQUIRE(slice_model.objects.front()->volumes.size() == 5);
    farm_require_studio_match(slice_model, config, profile, profile_dir, studio, "copies5");
}

static BoundingBoxf3 farm_volume_box(const ModelVolume* volume)
{
    const BoundingBoxf3 local = volume->mesh().bounding_box();
    const Transform3d matrix = volume->get_matrix();
    BoundingBoxf3 box;
    for (int corner = 0; corner < 8; ++corner) {
        const Vec3d point((corner & 1) ? local.max.x() : local.min.x(),
                          (corner & 2) ? local.max.y() : local.min.y(),
                          (corner & 4) ? local.max.z() : local.min.z());
        box.merge(matrix * point);
    }
    return box;
}

static bool farm_boxes_separated(const BoundingBoxf3& a, const BoundingBoxf3& b, double gap)
{
    return a.max.x() + gap <= b.min.x() + 1e-6 || b.max.x() + gap <= a.min.x() + 1e-6 ||
           a.max.y() + gap <= b.min.y() + 1e-6 || b.max.y() + gap <= a.min.y() + 1e-6;
}

TEST_CASE("Farm unit scores one and two columns and keeps the higher score", "[QuadroFarm]")
{
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);

    Model source = farm_plate_models(6);
    QuadroFarmUnitRequest request = farm_unit_request(6, &profile);
    DynamicPrintConfig config = farm_slice_config();
    request.print_config = &config;
    Model slice_model;
    QuadroFarmUnit unit;
    REQUIRE(quadro_farm_build_unit(source, request, slice_model, unit));
    REQUIRE(unit.merged);
    REQUIRE(unit.layouts.size() >= 2);

    const QuadroFarmLayoutScore* one = nullptr;
    const QuadroFarmLayoutScore* two = nullptr;
    for (const QuadroFarmLayoutScore& layout : unit.layouts) {
        UNSCOPED_INFO("columns " << layout.columns << " copies " << layout.copies << " score " << layout.score);
        std::cout << "Farm unit candidate: " << layout.columns << " columns, " << layout.copies
                  << " copies, " << layout.score << " pieces, score " << layout.score << "\n";
        if (layout.columns == 1)
            one = &layout;
        if (layout.columns == 2)
            two = &layout;
    }
    REQUIRE(one != nullptr);
    REQUIRE(two != nullptr);
    REQUIRE(one->score == one->copies * 6);
    REQUIRE(two->score == two->copies * 6);

    const QuadroFarmLayoutScore* best = &unit.layouts.front();
    for (const QuadroFarmLayoutScore& layout : unit.layouts) {
        if (layout.score > best->score || (layout.score == best->score && layout.columns < best->columns))
            best = &layout;
    }
    REQUIRE(unit.columns == best->columns);
    REQUIRE(unit.copies == best->copies);
    REQUIRE(best->score == std::max(one->score, two->score));
    if (unit.columns == 1) {
        std::vector<BoundingBoxf3> boxes;
        for (const ModelVolume* volume : slice_model.objects.front()->volumes)
            boxes.push_back(farm_volume_box(volume));
        REQUIRE(boxes.size() == 6);
        const double column_x = 0.5 * (boxes.front().min.x() + boxes.front().max.x());
        for (size_t i = 0; i < boxes.size(); ++i) {
            const double cx = 0.5 * (boxes[i].min.x() + boxes[i].max.x());
            REQUIRE(std::abs(cx - column_x) <= 1.0);
            if (i > 0)
                REQUIRE(boxes[i].min.y() + 1e-6 >= boxes[i - 1].max.y() + request.min_gap);
        }
    }

    Model again;
    QuadroFarmUnit repeat;
    REQUIRE(quadro_farm_build_unit(source, request, again, repeat));
    REQUIRE(repeat.columns == unit.columns);
    REQUIRE(quadro_farm_unit_key(source, request) == quadro_farm_unit_key(source, request));
    REQUIRE(again.objects.front()->volumes.size() == slice_model.objects.front()->volumes.size());
    for (size_t i = 0; i < slice_model.objects.front()->volumes.size(); ++i) {
        const BoundingBoxf3 a = farm_volume_box(slice_model.objects.front()->volumes[i]);
        const BoundingBoxf3 b = farm_volume_box(again.objects.front()->volumes[i]);
        REQUIRE_THAT(a.min.x(), Catch::Matchers::WithinAbs(b.min.x(), 1e-6));
        REQUIRE_THAT(a.min.y(), Catch::Matchers::WithinAbs(b.min.y(), 1e-6));
    }

    const std::string studio = farm_studio_root();
    REQUIRE(boost::filesystem::exists(studio));
    farm_require_studio_match(slice_model, config, profile, profile_dir, studio, "columns");
}

TEST_CASE("Farm unit balances a long model with short models and keeps the gap", "[QuadroFarm]")
{
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);

    Model source;
    {
        ModelObject* object = source.add_object();
        object->name = "long";
        object->add_volume(make_cube(12, 70, 10));
        object->add_instance();
        object->instances.front()->set_offset(Vec3d(40, 20, 0));
    }
    for (int i = 0; i < 4; ++i) {
        ModelObject* object = source.add_object();
        object->name = "short" + std::to_string(i + 1);
        object->add_volume(make_cube(12, 18, 10));
        object->add_instance();
        object->instances.front()->set_offset(Vec3d(40, 100.0 + 24.0 * i, 0));
    }

    QuadroFarmUnitRequest request = farm_unit_request(5, &profile);
    DynamicPrintConfig config = farm_slice_config();
    request.print_config = &config;
    Model slice_model;
    QuadroFarmUnit unit;
    REQUIRE(quadro_farm_build_unit(source, request, slice_model, unit));
    REQUIRE(unit.merged);
    for (const QuadroFarmLayoutScore& layout : unit.layouts)
        std::cout << "Farm unit mixed candidate: " << layout.columns << " columns, " << layout.copies
                  << " copies, score " << layout.score << "\n";
    REQUIRE(unit.columns >= 2);
    REQUIRE(slice_model.objects.front()->volumes.size() == 5);

    std::vector<BoundingBoxf3> boxes;
    for (const ModelVolume* volume : slice_model.objects.front()->volumes)
        boxes.push_back(farm_volume_box(volume));
    for (size_t i = 0; i < boxes.size(); ++i) {
        for (size_t j = i + 1; j < boxes.size(); ++j)
            REQUIRE(farm_boxes_separated(boxes[i], boxes[j], request.min_gap));
    }

    std::vector<double> column_x;
    std::vector<double> column_top;
    std::vector<double> column_bottom;
    for (const BoundingBoxf3& box : boxes) {
        const double cx = 0.5 * (box.min.x() + box.max.x());
        size_t column = column_x.size();
        for (size_t i = 0; i < column_x.size(); ++i) {
            if (std::abs(column_x[i] - cx) <= 1.0) {
                column = i;
                break;
            }
        }
        if (column == column_x.size()) {
            column_x.push_back(cx);
            column_top.push_back(box.max.y());
            column_bottom.push_back(box.min.y());
        } else {
            column_top[column] = std::max(column_top[column], box.max.y());
            column_bottom[column] = std::min(column_bottom[column], box.min.y());
        }
    }
    REQUIRE(column_x.size() == size_t(unit.columns));
    double tallest = 0;
    double shortest = 1e9;
    for (size_t i = 0; i < column_x.size(); ++i) {
        const double height = column_top[i] - column_bottom[i];
        tallest = std::max(tallest, height);
        shortest = std::min(shortest, height);
    }
    REQUIRE(tallest - shortest <= 70.0 + 1e-6);
}

TEST_CASE("Farm unit keeps a single model and a single-column layout unchanged", "[QuadroFarm]")
{
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);

    Model one = farm_plate_models(1);
    QuadroFarmUnitRequest one_request = farm_unit_request(1, &profile);
    DynamicPrintConfig config = farm_slice_config();
    one_request.print_config = &config;
    Model one_slice;
    QuadroFarmUnit one_unit;
    REQUIRE(quadro_farm_build_unit(one, one_request, one_slice, one_unit));
    REQUIRE_FALSE(one_unit.merged);
    REQUIRE(one_unit.columns == 1);
    REQUIRE(one_unit.model_count == 1);
    REQUIRE(one_slice.objects.empty());

    Model source = farm_plate_models(6);
    QuadroFarmUnitRequest request = farm_unit_request(6, &profile);
    request.print_config = &config;
    Model slice_model;
    QuadroFarmUnit unit;
    const auto started = std::chrono::steady_clock::now();
    REQUIRE(quadro_farm_build_unit(source, request, slice_model, unit));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    std::cout << "Farm unit layout search ms=" << ms << " columns=" << unit.columns
              << " copies=" << unit.copies << "\n";
    REQUIRE(ms < 2000);
    REQUIRE(unit.merged);

    std::string cached_key;
    Model cached_slice;
    QuadroFarmUnit cached_unit;
    REQUIRE(quadro_farm_cached_unit(source, request, cached_slice, cached_unit, cached_key));
    REQUIRE(cached_unit.columns == unit.columns);
    const ObjectID cached_id = cached_slice.objects.front()->id();
    REQUIRE(quadro_farm_cached_unit(source, request, cached_slice, cached_unit, cached_key));
    REQUIRE(cached_slice.objects.front()->id() == cached_id);
    REQUIRE(cached_unit.columns == unit.columns);
    REQUIRE(cached_unit.merged);
}

TEST_CASE("Farm unit rejects a row that does not fit and reports how many models fit", "[QuadroFarm]")
{
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);

    Model source;
    for (int i = 0; i < 3; ++i) {
        ModelObject* object = source.add_object();
        object->name = "long" + std::to_string(i + 1);
        object->add_volume(make_cube(10, 100, 10));
        object->add_instance();
        object->instances.front()->set_offset(Vec3d(40, 10.0 + 110.0 * i, 0));
    }
    QuadroFarmUnitRequest request = farm_unit_request(3, &profile);
    // One 10 mm column fits the head; a second column does not, so the tall stack still fails.
    request.head_x_span = 12;
    DynamicPrintConfig config = farm_slice_config();
    request.print_config = &config;
    Model slice_model;
    QuadroFarmUnit unit;
    REQUIRE_FALSE(quadro_farm_build_unit(source, request, slice_model, unit));
    REQUIRE(has_code(unit.errors, "SLICE_UNIT_FIT"));
    REQUIRE(unit.errors.front().message.find("Farm unit is") != std::string::npos);
    REQUIRE(unit.errors.front().message.find("usable area is") != std::string::npos);
    REQUIRE(unit.errors.front().message.find("At most 2 models fit") != std::string::npos);
}

TEST_CASE("Farm GUI sources do not include QuadroFarm.hpp through the system path", "[QuadroFarm]")
{
    const boost::filesystem::path root = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "src" / "slic3r";
    REQUIRE(boost::filesystem::is_directory(root));

    std::vector<std::string> bad;
    for (boost::filesystem::recursive_directory_iterator it(root), end; it != end; ++it) {
        if (!boost::filesystem::is_regular_file(it->path()))
            continue;
        const std::string ext = it->path().extension().string();
        if (ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".mm")
            continue;
        std::ifstream in(it->path().string());
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (text.find("#include \"libslic3r/QuadroFarm.hpp\"") != std::string::npos ||
            text.find("#include \"libslic3r/QuadroCalibCache.hpp\"") != std::string::npos)
            bad.push_back(it->path().string());
    }

    std::string listed;
    for (const std::string& path : bad) {
        if (!listed.empty())
            listed += ", ";
        listed += path;
    }
    INFO("src/slic3r must include QuadroFarm.hpp as ../../libslic3r/QuadroFarm.hpp or via QuadroModeBar.hpp: " << listed);
    REQUIRE(bad.empty());
}

namespace {

struct ScopedCalibDataDir
{
    std::string previous{data_dir()};
    boost::filesystem::path dir;
    explicit ScopedCalibDataDir(const char* name)
    {
        dir = boost::filesystem::temp_directory_path() / (std::string("quadro-calib-") + name);
        boost::filesystem::remove_all(dir);
        boost::filesystem::create_directories(dir);
        set_data_dir(dir.string());
    }
    ~ScopedCalibDataDir()
    {
        set_data_dir(previous);
        boost::system::error_code ec;
        boost::filesystem::remove_all(dir, ec);
    }
};

QuadroCalibRecord make_record(const std::string& dev_id, const std::string& body, double mtime, long long size)
{
    QuadroCalibRecord record;
    record.dev_id = dev_id;
    record.fetched_at = "2026-12-22T10:00:00";
    record.fingerprint = body;
    record.files["printer.cfg"] = body;
    record.stamps.push_back({"printer.cfg", mtime, size});
    return record;
}

} // namespace

TEST_CASE("Calibration freshness skips download when mtime and size match", "[QuadroFarm][QuadroCalib]")
{
    QuadroCalibRecord cached = make_record("printer-a", "cfg-a", 100.0, 12);
    std::vector<QuadroCalibFileStamp> same{{"printer.cfg", 100.0, 12}};
    std::vector<QuadroCalibFileStamp> changed_mtime{{"printer.cfg", 101.0, 12}};
    std::vector<QuadroCalibFileStamp> changed_size{{"printer.cfg", 100.0, 13}};

    REQUIRE_FALSE(quadro_calib_needs_download(cached, same, false));
    REQUIRE(quadro_calib_needs_download(cached, changed_mtime, false));
    REQUIRE(quadro_calib_needs_download(cached, changed_size, false));
    REQUIRE(quadro_calib_needs_download(cached, same, true));
}

TEST_CASE("Calibration cache is stored separately for each printer", "[QuadroFarm][QuadroCalib]")
{
    ScopedCalibDataDir scoped("per-printer");
    quadro_calib_cache_store(make_record("printer-a", "mesh-a", 10.0, 6));
    quadro_calib_cache_store(make_record("printer-b", "mesh-b", 20.0, 6));

    QuadroCalibRecord loaded_a;
    QuadroCalibRecord loaded_b;
    REQUIRE(quadro_calib_cache_load("printer-a", loaded_a));
    REQUIRE(quadro_calib_cache_load("printer-b", loaded_b));
    REQUIRE(loaded_a.files.at("printer.cfg") == "mesh-a");
    REQUIRE(loaded_b.files.at("printer.cfg") == "mesh-b");
    REQUIRE(loaded_a.fingerprint == "mesh-a");
    REQUIRE(loaded_b.fingerprint == "mesh-b");
    REQUIRE(loaded_a.stamps.front().mtime == 10.0);
    REQUIRE(loaded_b.stamps.front().mtime == 20.0);

    QuadroCalibRecord missing;
    REQUIRE_FALSE(quadro_calib_cache_load("printer-c", missing));
}

TEST_CASE("Farm export is blocked when the printer calibration fingerprint changed", "[QuadroFarm][QuadroCalib]")
{
    REQUIRE_FALSE(quadro_calib_export_blocked("", "abc"));
    REQUIRE_FALSE(quadro_calib_export_blocked("abc", "abc"));
    REQUIRE(quadro_calib_export_blocked("abc", "xyz"));
    REQUIRE(quadro_calib_export_blocked("abc", ""));
}

TEST_CASE("A SAVE_CONFIG backup does not trigger a calibration download", "[QuadroFarm][QuadroCalib]")
{
    QuadroCalibRecord cached;
    cached.dev_id = "printer-a";
    cached.fingerprint = "cfg-a";
    cached.files["printer.cfg"] = "[include macros.cfg]\n";
    cached.files["macros.cfg"] = "[gcode_macro PRINT_HOME]\n";
    cached.files["bed_pin_offsets.json"] = "{}";
    cached.stamps = {
        {"printer.cfg", 100.0, 20},
        {"macros.cfg", 100.0, 24},
        {"bed_pin_offsets.json", 100.0, 2}
    };
    std::vector<QuadroCalibFileStamp> remote = cached.stamps;
    remote.push_back({"printer-20261222_105700.cfg", 200.0, 20});

    const std::vector<std::string> tracked = quadro_calib_tracked_names(cached.files);
    REQUIRE(std::find(tracked.begin(), tracked.end(), "printer.cfg") != tracked.end());
    REQUIRE(std::find(tracked.begin(), tracked.end(), "macros.cfg") != tracked.end());
    REQUIRE(std::find(tracked.begin(), tracked.end(), "bed_pin_offsets.json") != tracked.end());
    REQUIRE(std::find(tracked.begin(), tracked.end(), "printer-20261222_105700.cfg") == tracked.end());
    REQUIRE_FALSE(quadro_calib_needs_download(cached, remote, false));
}

TEST_CASE("Estimated Farm export stays blocked until the plate is sliced again", "[QuadroFarm][QuadroCalib]")
{
    quadro_calib_clear_slice_fingerprint();
    quadro_calib_set_slice_fingerprint("printer-a", k_quadro_estimated_fingerprint);
    REQUIRE(quadro_calib_slice_is_estimated());
    REQUIRE(quadro_calib_export_blocked(quadro_calib_slice_fingerprint(), ""));
    REQUIRE(quadro_calib_export_blocked(quadro_calib_slice_fingerprint(), "real-calibration"));

    // Calibration arrived. The previous estimated G-code is still the sliced result.
    REQUIRE(quadro_calib_slice_is_estimated());
    REQUIRE(quadro_calib_export_blocked(quadro_calib_slice_fingerprint(), "real-calibration"));

    quadro_calib_set_slice_fingerprint("printer-a", "real-calibration");
    REQUIRE_FALSE(quadro_calib_slice_is_estimated());
    REQUIRE_FALSE(quadro_calib_export_blocked(quadro_calib_slice_fingerprint(), "real-calibration"));
    quadro_calib_clear_slice_fingerprint();
}

TEST_CASE("Legacy printer profiles migrate into the per-printer record", "[QuadroFarm][QuadroCalib]")
{
    ScopedCalibDataDir scoped("migrate");
    const boost::filesystem::path legacy = boost::filesystem::path(data_dir()) / "quadro_farm" / "printer_a.profile";
    boost::filesystem::create_directories(legacy.parent_path());
    {
        std::ofstream out(legacy.string());
        out << "machine printer-a\n"
               "fetched 2026-12-22T10:00:00\n"
               "mesh_name default\n"
               "mesh 0 300 0 300 3 3\n"
               "mesh_interp lagrange 0.2 2 2 1\n"
               "fingerprint legacy-fp\n"
               "fade 1 0\n"
               "row 0 0 0\n"
               "row 0 0 0\n"
               "row 0 0 0\n";
        for (int t = 0; t < 4; ++t) {
            out << "offset " << t << " 0 0 0\n";
            out << "carriage " << t << " 0 300 0\n";
            out << "extruder " << t << " 0.4 1.75 0 300 fan\n";
        }
        out << "axis y 0 300\n"
               "axis z 0 300\n"
               "limits 500 10000 15 56.25 120\n"
               "macros 1 1 1\n";
    }

    QuadroMachineProfile profile;
    REQUIRE(quadro_farm_cache_load("printer-a", profile));
    REQUIRE(profile.fingerprint == "legacy-fp");
    QuadroCalibRecord record;
    REQUIRE(quadro_calib_cache_load("printer-a", record));
    REQUIRE(record.fingerprint == "legacy-fp");
}

TEST_CASE("Removing a printer deletes its calibration cache", "[QuadroFarm][QuadroCalib]")
{
    ScopedCalibDataDir scoped("erase");
    quadro_calib_cache_store(make_record("printer-a", "mesh-a", 10.0, 6));
    const boost::filesystem::path dir = boost::filesystem::path(data_dir()) / "quadro_farm" / "printer_a";
    REQUIRE(boost::filesystem::exists(dir / "record.json"));
    REQUIRE_FALSE(boost::filesystem::exists(dir / "record.json.partial"));
    quadro_calib_cache_erase("printer-a");
    REQUIRE_FALSE(boost::filesystem::exists(dir));
    QuadroCalibRecord missing;
    REQUIRE_FALSE(quadro_calib_cache_load("printer-a", missing));
}

TEST_CASE("Farm copy search can exceed 40 and stays fast", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);
    QuadroModelFootprint cube;
    cube.min_x = 10;
    cube.min_y = 10;
    cube.max_x = 20;
    cube.max_y = 20;
    const auto started = std::chrono::steady_clock::now();
    const QuadroFarmPlan plan = quadro_farm_preview_plan(profile, cube, 0, 0.2, 0.2, 0.4, 10.0, "0x0,300x0,300x300,0x300");
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
    std::cout << "Farm copy search us=" << us << " count=" << plan.count << std::endl;
    REQUIRE(plan.ok());
    REQUIRE(plan.count > 40);
    REQUIRE(plan.count % 4 == 0);
    REQUIRE(plan.count <= k_quadro_farm_count_cap);
    REQUIRE(us < 2000000);
    const QuadroFarmPlan sixty_four = quadro_farm_preview_plan(profile, cube, 64, 0.2, 0.2, 0.4, 10.0, "0x0,300x0,300x300,0x300");
    REQUIRE(sixty_four.ok());
    REQUIRE(sixty_four.count == 64);
    const QuadroFarmPlan hundred = quadro_farm_preview_plan(profile, cube, 100, 0.2, 0.2, 0.4, 10.0, "0x0,300x0,300x300,0x300");
    REQUIRE(hundred.ok());
    REQUIRE(hundred.count == 100);
}

TEST_CASE("Farm Mode matches Studio for 64 and 100 copies of a 10 mm cube", "[QuadroFarm]")
{
    const std::string profile_dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(profile_dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(profile_dir + "/bed_pin_offsets.json");
    const QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);
    const std::string studio = farm_studio_root();
    REQUIRE(boost::filesystem::exists(studio + "/cli.py"));
    Model source = farm_plate_models(1);
    DynamicPrintConfig config = farm_slice_config();
    for (int copies : {64, 100})
        farm_require_studio_match(source, config, profile, profile_dir, studio, "cube10_" + std::to_string(copies), copies);
}

TEST_CASE("Farm rewrite copies slice thumbnails to the start of the file", "[QuadroFarm]")
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_farm";
    std::map<std::string, std::string> files;
    files["printer.cfg"] = read_all(dir + "/printer.cfg");
    files["bed_pin_offsets.json"] = read_all(dir + "/bed_pin_offsets.json");
    QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    REQUIRE(profile.ok);
    std::string mesh_error;
    REQUIRE(profile.mesh.build(mesh_error));

    QuadroFarmJob job;
    job.mode = QuadroProductionMode::Farm;
    job.profile = profile;
    quadro_farm_set_job(job);

    const std::string generated = "; generated by CoPrintSlicer 2.5.3";
    const std::string thumbs =
        "; THUMBNAIL_BLOCK_START\n"
        ";\n"
        "; thumbnail begin 16x16 8\n"
        "; AAAAAAAA\n"
        "; thumbnail end\n"
        "; THUMBNAIL_BLOCK_END\n"
        "\n"
        "; THUMBNAIL_BLOCK_START\n"
        ";\n"
        "; thumbnail begin 32x32 8\n"
        "; BBBBBBBB\n"
        "; thumbnail end\n"
        "; THUMBNAIL_BLOCK_END\n"
        "\n";
    const std::string stats =
        "; estimated printing time (normal mode) = 1h 2m 3s\n"
        "; filament used [mm] = 123.45\n"
        "; total layers count = 50\n";

    std::string slice = read_all(dir + "/cube_input_pa.gcode");
    REQUIRE(slice.find(generated + "\n") == 0);
    slice.insert(generated.size() + 1, thumbs + stats);

    const boost::filesystem::path path = boost::filesystem::temp_directory_path() / "quadro_farm_thumb_rewrite.gcode";
    {
        std::ofstream out(path.string(), std::ios::binary | std::ios::trunc);
        out << slice;
    }

    std::string error;
    REQUIRE(quadro_rewrite_farm_file(path.string(), "farm", 4, error, nullptr));
    REQUIRE(error.empty());
    const std::string farm = read_all(path.string());
    const std::string prefix = generated + "\n\n" + thumbs;
    REQUIRE(farm.size() > prefix.size());
    REQUIRE(farm.compare(0, prefix.size(), prefix) == 0);
    REQUIRE(farm.find(stats) == std::string::npos);
    REQUIRE(farm.find("foundation_layers=") != std::string::npos);
    boost::filesystem::remove(path);
}

TEST_CASE("Unreachable printers are remembered until the refresh clears them", "[QuadroFarm][QuadroCalib]")
{
    QuadroCalibTimeouts timeouts = quadro_calib_get_timeouts();
    timeouts.unreachable_s = 60;
    quadro_calib_set_timeouts(timeouts);
    quadro_calib_clear_unreachable("printer-a");
    REQUIRE_FALSE(quadro_calib_unreachable_remembered("printer-a"));
    quadro_calib_remember_unreachable("printer-a");
    REQUIRE(quadro_calib_unreachable_remembered("printer-a"));
    quadro_calib_clear_unreachable("printer-a");
    REQUIRE_FALSE(quadro_calib_unreachable_remembered("printer-a"));
}
