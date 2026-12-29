#include <catch2/catch_test_macros.hpp>

#include "libslic3r/QuadroCopy.hpp"
#include "libslic3r/QuadroFarm.hpp"
#include "test_utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

static std::string read_all(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

static QuadroMachineProfile copy_profile()
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_copy";
    std::map<std::string, std::string> files;
    files["config/printer.cfg"] = read_all(dir + "/printer.cfg");
    files["config/heads.cfg"] = read_all(dir + "/heads.cfg");
    files["config/macros.cfg"] = read_all(dir + "/macros.cfg");
    files["config/bed_pin_offsets.json"] = read_all(dir + "/bed_pin_offsets.json");
    return quadro_parse_config_files(files, "");
}

static std::vector<std::string> command_lines(const std::string& text)
{
    std::vector<std::string> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const auto hash = line.find(';');
        if (hash != std::string::npos)
            line = line.substr(0, hash);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        if (!line.empty())
            out.push_back(line);
    }
    return out;
}

static bool token_close(const std::string& a, const std::string& b)
{
    if (a == b)
        return true;
    char* end_a = nullptr;
    char* end_b = nullptr;
    const double va = std::strtod(a.c_str(), &end_a);
    const double vb = std::strtod(b.c_str(), &end_b);
    if (end_a == a.c_str() || end_b == b.c_str() || *end_a != '\0' || *end_b != '\0')
        return false;
    return std::abs(va - vb) <= 0.001;
}

static bool commands_match(const std::string& ours, const std::string& qps, std::string& detail)
{
    const std::vector<std::string> left = command_lines(ours);
    const std::vector<std::string> right = command_lines(qps);
    if (left.size() != right.size()) {
        detail = "command count " + std::to_string(left.size()) + " vs " + std::to_string(right.size());
        return false;
    }
    for (size_t i = 0; i < left.size(); ++i) {
        std::istringstream as(left[i]), bs(right[i]);
        std::vector<std::string> at, bt;
        std::string tok;
        while (as >> tok)
            at.push_back(tok);
        while (bs >> tok)
            bt.push_back(tok);
        if (at.size() != bt.size() || at.empty() || at[0] != bt[0]) {
            detail = "line " + std::to_string(i + 1) + ": " + left[i] + " vs " + right[i];
            return false;
        }
        for (size_t t = 1; t < at.size(); ++t) {
            if (at[t] == bt[t])
                continue;
            const char ka = at[t][0];
            const char kb = bt[t][0];
            if (ka == kb && std::strchr("XYZEFS", ka) && token_close(at[t].substr(1), bt[t].substr(1)))
                continue;
            if (at[t].find('=') != std::string::npos && bt[t].find('=') != std::string::npos) {
                const auto ea = at[t].find('=');
                const auto eb = bt[t].find('=');
                if (at[t].substr(0, ea) == bt[t].substr(0, eb) && token_close(at[t].substr(ea + 1), bt[t].substr(eb + 1)))
                    continue;
            }
            detail = "line " + std::to_string(i + 1) + ": " + left[i] + " vs " + right[i];
            return false;
        }
    }
    return true;
}

TEST_CASE("Copy Mode matches the Orca cube golden", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = copy_profile();
    REQUIRE(profile.ok);
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_copy";
    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_copy_generate_gcode(dir + "/orca_cube.gcode", profile, gcode, error, &plan));
    REQUIRE(plan.count == 2);
    REQUIRE(plan.foundation_layers >= k_quadro_farm_foundation_min);
    REQUIRE(plan.foundation_layers <= k_quadro_farm_foundation_max);
    REQUIRE(gcode.find("foundation_layers=" + std::to_string(plan.foundation_layers)) != std::string::npos);
    REQUIRE(gcode.find("COPY MODE: layers " + std::to_string(plan.foundation_layers + 1) + "..") != std::string::npos);
    REQUIRE(plan.slots.size() == 2);
    REQUIRE(plan.slots[0].tool == k_quadro_copy_primary_head);
    REQUIRE(plan.slots[1].tool == k_quadro_copy_follow_head);
    REQUIRE(plan.slots[0].x0 < plan.slots[1].x0);
    REQUIRE(plan.heads == quadro_copy_heads());
    REQUIRE(std::abs(plan.copy_delta[0] - profile.offsets[0].x) <= 0.001);
    REQUIRE(std::abs(plan.copy_delta[1] - (plan.sync_pitch + profile.offsets[1].x)) <= 0.001);
    std::string detail;
    INFO(detail);
    REQUIRE(commands_match(gcode, read_all(dir + "/orca_cube_copy_2x.gcode"), detail));
    REQUIRE(gcode.find("M117 Copy Mode complete") != std::string::npos);
    REQUIRE(gcode.find("M104 T2 S0") != std::string::npos);
    REQUIRE(gcode.find("M104 T3 S0") != std::string::npos);
}

TEST_CASE("Copy Mode matches the shark golden", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = copy_profile();
    REQUIRE(profile.ok);
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_copy";
    std::string gcode, error;
    REQUIRE(quadro_copy_generate_gcode(dir + "/sharks_single.gcode", profile, gcode, error, nullptr));
    std::string detail;
    INFO(detail);
    REQUIRE(commands_match(gcode, read_all(dir + "/sharks_single_copy_2x.gcode"), detail));
}

TEST_CASE("Copy Mode refuses a model that does not fit", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = copy_profile();
    REQUIRE(profile.ok);
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/too_large.gcode";
    std::string gcode, error;
    REQUIRE_FALSE(quadro_copy_generate_gcode(path, profile, gcode, error, nullptr));
    INFO(error);
    REQUIRE_FALSE(error.empty());
    REQUIRE((error.find("fit") != std::string::npos || error.find("PLAN_DOES_NOT_FIT") != std::string::npos ||
             error.find("do not fit") != std::string::npos || error.find("PLAN_BED_BOUNDS") != std::string::npos ||
             error.find("PLAN_MESH_COVERAGE") != std::string::npos || error.find("PLAN_TOOL_REACH") != std::string::npos ||
             error.find("PLAN_COPY_LIMITS") != std::string::npos || error.find("PLAN_PARKED_HEADS_CLEAR") != std::string::npos));
}

TEST_CASE("Copy Mode prints with heads T0 and T1", "[QuadroCopy]")
{
    REQUIRE(quadro_copy_heads() == std::vector<int>{0, 1});
}

static QuadroEngineCall copy_override_call(int foundation)
{
    QuadroEngineCall call;
    call.heads = quadro_copy_heads();
    call.count = k_quadro_copy_count;
    call.foundation_layers = foundation;
    call.standby_temp = 140;
    call.timed_preheat = true;
    call.omit_pa_when_unset = false;
    call.title = "Copy Mode";
    return call;
}

static QuadroMachineProfile flat_copy_profile(double t1_z = 0)
{
    QuadroMachineProfile profile = copy_profile();
    REQUIRE(profile.ok);
    profile.offsets = {};
    profile.offsets[1].z = t1_z;
    std::fill(profile.mesh.points.begin(), profile.mesh.points.end(), 0.0);
    std::string error;
    REQUIRE(profile.mesh.build(error));
    return profile;
}

TEST_CASE("Copy Mode keeps a forced foundation of 5", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = copy_profile();
    REQUIRE(profile.ok);
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_copy";
    const QuadroEngineCall call = copy_override_call(5);
    for (const char* input : {"orca_cube.gcode", "sharks_single.gcode"}) {
        std::string gcode, error;
        QuadroFarmPlan plan;
        REQUIRE(quadro_engine_generate_gcode(dir + "/" + input, profile, call, gcode, error, &plan));
        REQUIRE(plan.foundation_layers == 5);
        REQUIRE(gcode.find("foundation_layers=5") != std::string::npos);
        REQUIRE(gcode.find("COPY MODE: layers 6..") != std::string::npos);
    }
}

TEST_CASE("Copy Mode uses three foundation layers on a flat bed with no offsets", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = flat_copy_profile();
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode";
    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_copy_generate_gcode(path, profile, gcode, error, &plan));
    REQUIRE(plan.foundation_layers == k_quadro_farm_foundation_min);
    REQUIRE(std::abs(plan.head_delta) < 1e-9);
    REQUIRE(gcode.find("foundation_layers=3") != std::string::npos);
    REQUIRE(gcode.find("COPY MODE: layers 4..") != std::string::npos);
    REQUIRE(gcode.find("CURRENT_LAYER=4") != std::string::npos);
}

TEST_CASE("Copy Mode raises the foundation when the head difference is large", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = flat_copy_profile(0.70);
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode";
    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_copy_generate_gcode(path, profile, gcode, error, &plan));
    REQUIRE(std::abs(plan.head_delta - 0.70) < 1e-9);
    REQUIRE(plan.foundation_layers > k_quadro_farm_foundation_min);
    REQUIRE(plan.foundation_layers <= k_quadro_farm_foundation_max);
    const std::string transition = std::to_string(plan.foundation_layers + 1);
    REQUIRE(gcode.find("COPY MODE: layers " + transition + "..") != std::string::npos);
    REQUIRE(gcode.find("CURRENT_LAYER=" + transition) != std::string::npos);
    REQUIRE(gcode.find("CURRENT_LAYER=" + std::to_string(plan.foundation_layers)) == std::string::npos);
}

TEST_CASE("Copy Mode rejects a head difference that needs more than 8 foundation layers", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = flat_copy_profile(2.0);
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode";
    std::string gcode, error;
    REQUIRE_FALSE(quadro_copy_generate_gcode(path, profile, gcode, error, nullptr));
    REQUIRE(error.find("Head difference") != std::string::npos);
    REQUIRE(error.find("foundation layers can absorb") != std::string::npos);
}

TEST_CASE("Copy Mode preview and generate choose the same foundation", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = flat_copy_profile(0.70);
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode";
    std::string gcode, error;
    QuadroFarmPlan generated;
    REQUIRE(quadro_copy_generate_gcode(path, profile, gcode, error, &generated));
    REQUIRE(generated.foundation_layers > k_quadro_farm_foundation_min);
    const QuadroFarmSlot& slot = generated.slots.front();
    const QuadroModelFootprint footprint{slot.x0, slot.y0, slot.x1, slot.y1};
    const QuadroFarmPlan preview = quadro_copy_preview_plan(profile, footprint, 0.2, 0.2, 0.4, 1.4, "0x0,300x0,300x300,0x300");
    REQUIRE(preview.errors.empty());
    REQUIRE(preview.foundation_layers == generated.foundation_layers);
    REQUIRE(std::abs(preview.head_delta - generated.head_delta) < 1e-6);
}

TEST_CASE("Copy Mode preview reports a model shorter than the foundation", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = flat_copy_profile();
    const QuadroModelFootprint footprint{100, 100, 140, 140};
    const QuadroFarmPlan preview = quadro_copy_preview_plan(profile, footprint, 0.2, 0.2, 0.4, 0.6, "0x0,300x0,300x300,0x300");
    REQUIRE(preview.errors.size() == 1);
    REQUIRE(preview.errors.front().code == "PLAN_FOUNDATION");
    REQUIRE(preview.errors.front().message == "The model has 3 layers; a 3-layer foundation needs at least 4 layers.");
}

TEST_CASE("Copy Mode names itself when the layer height is unsuitable", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = flat_copy_profile();
    std::string slice = read_all(std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode");
    const std::string key = "; layer_height = 0.2\n";
    const auto at = slice.find(key);
    REQUIRE(at != std::string::npos);
    slice.replace(at, key.size(), "; layer_height = 0.30\n");
    ScopedTemporaryFile file(".gcode");
    std::ofstream(file.string(), std::ios::binary) << slice;
    std::string gcode, error;
    REQUIRE_FALSE(quadro_copy_generate_gcode(file.string(), profile, gcode, error, nullptr));
    REQUIRE(error.find("not suitable for Copy Mode") != std::string::npos);
    REQUIRE(error.find("Farm") == std::string::npos);

    const QuadroModelFootprint footprint{100, 100, 140, 140};
    const QuadroFarmPlan preview = quadro_copy_preview_plan(profile, footprint, 0.2, 0.30, 0.4, 3.0, "0x0,300x0,300x300,0x300");
    REQUIRE(preview.errors.size() == 1);
    REQUIRE(preview.errors.front().code == "PLAN_LAYER_HEIGHT");
    REQUIRE(preview.errors.front().message.find("not suitable for Copy Mode") != std::string::npos);
    REQUIRE(preview.errors.front().message.find("Farm") == std::string::npos);
}

TEST_CASE("Copy Mode names itself when a slice command is unsupported", "[QuadroCopy]")
{
    const QuadroMachineProfile profile = copy_profile();
    REQUIRE(profile.ok);
    std::string slice = read_all(std::string(TEST_DATA_DIR) + "/quadro_farm/cube_input.gcode");
    const auto at = slice.find("end_print");
    REQUIRE(at != std::string::npos);
    slice.insert(at, "SET_DUAL_CARRIAGE CARRIAGE=carriage_t1 MODE=COPY\nUNKNOWN_MACRO\n");
    ScopedTemporaryFile file(".gcode");
    std::ofstream(file.string(), std::ios::binary) << slice;
    std::string gcode, error;
    REQUIRE_FALSE(quadro_copy_generate_gcode(file.string(), profile, gcode, error, nullptr));
    const std::string expected =
        "unsupported command SET_DUAL_CARRIAGE: carriage modes are owned by Copy Mode\n"
        "unsupported command UNKNOWN_MACRO: macro or command with unknown semantics; Copy Mode cannot tell whether it moves the toolhead, extrudes or changes machine state, so it cannot be replicated safely on four heads";
    REQUIRE(error == expected);
    REQUIRE(error.find("Farm") == std::string::npos);
}
