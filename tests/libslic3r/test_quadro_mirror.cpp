#include <catch2/catch_test_macros.hpp>

#include "libslic3r/QuadroCopy.hpp"
#include "libslic3r/QuadroFarm.hpp"
#include "test_utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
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

static QuadroMachineProfile mirror_profile()
{
    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_copy";
    std::map<std::string, std::string> files;
    files["config/printer.cfg"] = read_all(dir + "/printer.cfg");
    files["config/heads.cfg"] = read_all(dir + "/heads.cfg");
    files["config/macros.cfg"] = read_all(dir + "/macros.cfg");
    files["config/bed_pin_offsets.json"] = read_all(dir + "/bed_pin_offsets.json");
    return quadro_parse_config_files(files, "");
}

struct Xy
{
    double x = 0;
    double y = 0;
};

static bool parse_xy(const std::string& line, Xy& out)
{
    const auto x_at = line.find('X');
    const auto y_at = line.find('Y');
    if (x_at == std::string::npos || y_at == std::string::npos)
        return false;
    out.x = std::strtod(line.c_str() + x_at + 1, nullptr);
    out.y = std::strtod(line.c_str() + y_at + 1, nullptr);
    return true;
}

static std::vector<std::string> split_lines(const std::string& text)
{
    std::vector<std::string> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        out.push_back(line);
    }
    return out;
}

static std::vector<Xy> foundation_extrudes(const std::vector<std::string>& lines, int tool, int last_layer)
{
    std::vector<Xy> pts;
    bool in_part = false;
    int part_tool = -1;
    int part_layer = 0;
    for (const std::string& line : lines) {
        if (line.rfind("; FARM_PART ", 0) == 0) {
            const size_t tools_at = line.find("tools=");
            const size_t layer_at = line.find("layer=");
            part_tool = tools_at == std::string::npos ? -1 : std::atoi(line.c_str() + tools_at + 6);
            part_layer = layer_at == std::string::npos ? 0 : std::atoi(line.c_str() + layer_at + 6);
            in_part = part_tool == tool && part_layer >= 1 && part_layer <= last_layer;
            continue;
        }
        if (line.rfind("; FARM_", 0) == 0 || line.rfind("; =====", 0) == 0)
            in_part = false;
        if (!in_part || line.rfind("G1 ", 0) != 0 || line.find('E') == std::string::npos)
            continue;
        if (line.find('X') == std::string::npos)
            continue;
        Xy p;
        if (parse_xy(line, p))
            pts.push_back(p);
    }
    return pts;
}

static double parallel_axis(const std::string& line, char axis)
{
    const std::string key = std::string(" T") + axis + "=";
    const auto at = line.find(key);
    REQUIRE(at != std::string::npos);
    return std::strtod(line.c_str() + at + key.size(), nullptr);
}

static void check_mirror_output(double t1_offset_x)
{
    QuadroMachineProfile profile = mirror_profile();
    REQUIRE(profile.ok);
    profile.offsets[1].x = t1_offset_x;
    REQUIRE(quadro_mode_ready(QuadroProductionMode::Mirror));
    REQUIRE_FALSE(quadro_mode_ready(QuadroProductionMode::DualColor));

    const std::string dir = std::string(TEST_DATA_DIR) + "/quadro_copy";
    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_mirror_generate_gcode(dir + "/orca_cube.gcode", profile, gcode, error, &plan));
    INFO(error);
    REQUIRE(plan.mirror);
    REQUIRE(plan.count == 2);
    REQUIRE(plan.foundation_layers >= k_quadro_farm_foundation_min);
    REQUIRE(plan.foundation_layers <= k_quadro_farm_foundation_max);
    REQUIRE(plan.heads == quadro_copy_heads());

    const std::vector<std::string> lines = split_lines(gcode);
    int mirror_line = -1;
    int inactive_line = -1;
    int transition_line = -1;
    int copy_before_mirror = 0;
    const std::string transition = "CURRENT_LAYER=" + std::to_string(plan.foundation_layers + 1);
    for (int i = 0; i < (int)lines.size(); ++i) {
        if (lines[i].find("MODE=COPY") != std::string::npos && (mirror_line < 0 || i < mirror_line))
            ++copy_before_mirror;
        if (lines[i].find("MODE=MIRROR") != std::string::npos && mirror_line < 0)
            mirror_line = i;
        if (mirror_line >= 0 && inactive_line < 0 && lines[i].find("CARRIAGE=carriage_t1 MODE=INACTIVE") != std::string::npos)
            inactive_line = i;
        if (lines[i].find(transition) != std::string::npos && transition_line < 0)
            transition_line = i;
    }
    REQUIRE(mirror_line >= 0);
    REQUIRE(copy_before_mirror == 0);
    REQUIRE(transition_line >= 0);
    REQUIRE(mirror_line < transition_line);
    REQUIRE(gcode.find("MIRROR MODE: layers " + std::to_string(plan.foundation_layers + 1) + "..") != std::string::npos);
    REQUIRE(gcode.find("M117 Mirror Mode complete") != std::string::npos);
    REQUIRE(gcode.find("M104 T2 S0") != std::string::npos);
    REQUIRE(gcode.find("M104 T3 S0") != std::string::npos);
    REQUIRE(gcode.find("CARRIAGE=carriage_t2 MODE=COPY") == std::string::npos);
    REQUIRE(gcode.find("CARRIAGE=carriage_t3 MODE=COPY") == std::string::npos);
    REQUIRE(gcode.find("CARRIAGE=carriage_t2 MODE=MIRROR") == std::string::npos);
    REQUIRE(gcode.find("CARRIAGE=carriage_t3 MODE=MIRROR") == std::string::npos);

    const std::vector<Xy> t0 = foundation_extrudes(lines, 0, plan.foundation_layers);
    const std::vector<Xy> t1 = foundation_extrudes(lines, 1, plan.foundation_layers);
    REQUIRE_FALSE(t0.empty());
    REQUIRE(t0.size() == t1.size());
    for (size_t i = 0; i < t0.size(); ++i) {
        REQUIRE(std::abs(t1[i].x - (2.0 * plan.mirror_axis - t0[i].x + profile.offsets[1].x)) <= 0.001);
        REQUIRE(std::abs(t1[i].y - t0[i].y) <= 0.001);
    }

    double entry_t0 = 0, entry_t1 = 0;
    bool saw_entry = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("FARM_PARK mirror-entry") == std::string::npos)
            continue;
        REQUIRE(i + 1 < lines.size());
        REQUIRE(lines[i + 1].rfind("QUADRO_PARALLEL_MOVE", 0) == 0);
        entry_t0 = parallel_axis(lines[i + 1], '0');
        entry_t1 = parallel_axis(lines[i + 1], '1');
        saw_entry = true;
        break;
    }
    REQUIRE(saw_entry);
    REQUIRE(std::abs(entry_t1 - (2.0 * plan.mirror_axis - entry_t0 + profile.offsets[1].x)) <= 0.001);

    const double need = profile.min_clearance + 5.0;
    double xmin = 1e300, xmax = -1e300;
    bool in_sync = false;
    for (const std::string& line : lines) {
        if (line.find("MODE=MIRROR") != std::string::npos)
            in_sync = true;
        if (in_sync && line.find("MODE=INACTIVE") != std::string::npos)
            break;
        if (!in_sync || line.rfind("G1 ", 0) != 0 || line.find('X') == std::string::npos)
            continue;
        Xy p;
        if (!parse_xy(line, p))
            continue;
        xmin = std::min(xmin, p.x);
        xmax = std::max(xmax, p.x);
    }
    REQUIRE(xmax > xmin);
    const double closest = (2.0 * plan.mirror_axis - xmax + profile.offsets[1].x) - (xmax + profile.offsets[0].x);
    REQUIRE(closest + 1e-6 >= need);
    REQUIRE(xmin + profile.offsets[0].x >= profile.carriages[0].position_min - 1e-6);
    REQUIRE(xmax + profile.offsets[0].x <= profile.carriages[0].position_max + 1e-6);
    REQUIRE(2.0 * plan.mirror_axis - xmax + profile.offsets[1].x >= profile.carriages[1].position_min - 1e-6);
    REQUIRE(2.0 * plan.mirror_axis - xmin + profile.offsets[1].x <= profile.carriages[1].position_max + 1e-6);

    REQUIRE(inactive_line > mirror_line);
    int end_line = -1;
    int park_line = -1;
    for (int i = 0; i < (int)lines.size(); ++i) {
        if (lines[i].find("; ===== END =====") != std::string::npos)
            end_line = i;
        if (lines[i].find("FARM_PARK final-park") != std::string::npos)
            park_line = i;
    }
    REQUIRE(end_line > inactive_line);
    REQUIRE(park_line > inactive_line);
    for (int i = mirror_line; i < inactive_line; ++i) {
        const std::string& line = lines[i];
        REQUIRE(line.find("G28") == std::string::npos);
        REQUIRE(line.find("FARM_PARK") == std::string::npos);
        REQUIRE(line.find("FARM_PURGE") == std::string::npos);
        if (line.rfind("G1 ", 0) == 0 && line.find('X') != std::string::npos) {
            Xy p;
            REQUIRE(parse_xy(line, p));
            REQUIRE(p.x >= profile.mesh.min_x - 1e-3);
            REQUIRE(p.x <= profile.mesh.max_x + 1e-3);
        }
    }

    bool t2_e = false, t3_e = false;
    int active = 0;
    for (const std::string& line : lines) {
        if (line.rfind("ACTIVATE_EXTRUDER EXTRUDER=extruder2", 0) == 0)
            active = 2;
        else if (line.rfind("ACTIVATE_EXTRUDER EXTRUDER=extruder3", 0) == 0)
            active = 3;
        else if (line.rfind("ACTIVATE_EXTRUDER ", 0) == 0)
            active = 0;
        if ((active == 2 || active == 3) && line.rfind("G1 ", 0) == 0 && line.find('E') != std::string::npos) {
            const double e = std::strtod(line.c_str() + line.find('E') + 1, nullptr);
            if (e > 0) {
                if (active == 2)
                    t2_e = true;
                else
                    t3_e = true;
            }
        }
    }
    REQUIRE_FALSE(t2_e);
    REQUIRE_FALSE(t3_e);
}

TEST_CASE("Mirror Mode starts after the foundation and mirrors those layers", "[QuadroMirror]")
{
    check_mirror_output(0.0625);
    check_mirror_output(-1.5);
}

TEST_CASE("Mirror Mode refuses a model that does not fit", "[QuadroMirror]")
{
    const QuadroMachineProfile profile = mirror_profile();
    REQUIRE(profile.ok);
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/too_large.gcode";
    std::string gcode, error;
    REQUIRE_FALSE(quadro_mirror_generate_gcode(path, profile, gcode, error, nullptr));
    INFO(error);
    REQUIRE_FALSE(error.empty());
    REQUIRE((error.find("fit") != std::string::npos || error.find("PLAN_DOES_NOT_FIT") != std::string::npos ||
             error.find("do not fit") != std::string::npos || error.find("PLAN_BED_BOUNDS") != std::string::npos ||
             error.find("PLAN_MESH_COVERAGE") != std::string::npos || error.find("PLAN_TOOL_REACH") != std::string::npos ||
             error.find("PLAN_MIRROR_LIMITS") != std::string::npos || error.find("PLAN_MIRROR_CLEARANCE") != std::string::npos));
}

TEST_CASE("Mirror Mode file name uses the mirror_x2 stem", "[QuadroMirror]")
{
    const std::string tag = std::string("mirror") + "_x" + std::to_string(k_quadro_copy_count);
    REQUIRE(tag == "mirror_x2");
}

static QuadroEngineCall mirror_override_call(int foundation)
{
    QuadroEngineCall call;
    call.heads = quadro_copy_heads();
    call.count = k_quadro_copy_count;
    call.foundation_layers = foundation;
    call.standby_temp = 140;
    call.timed_preheat = true;
    call.omit_pa_when_unset = false;
    call.mirror = true;
    call.title = "Mirror Mode";
    return call;
}

// Bed that rises by slope per probe column, centered on the middle column.
static QuadroMachineProfile sloped_mirror_profile(double slope = 0, double t1_z = 0)
{
    QuadroMachineProfile profile = mirror_profile();
    REQUIRE(profile.ok);
    profile.offsets = {};
    profile.offsets[1].z = t1_z;
    QuadroBedMesh& mesh = profile.mesh;
    for (int row = 0; row < mesh.y_count; ++row)
        for (int col = 0; col < mesh.x_count; ++col)
            mesh.points[row * mesh.x_count + col] = (col - mesh.x_count / 2) * slope;
    std::string error;
    REQUIRE(mesh.build(error));
    return profile;
}

TEST_CASE("Mirror Mode keeps a forced foundation of 5", "[QuadroMirror]")
{
    const QuadroMachineProfile profile = mirror_profile();
    REQUIRE(profile.ok);
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode";
    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_engine_generate_gcode(path, profile, mirror_override_call(5), gcode, error, &plan));
    REQUIRE(plan.foundation_layers == 5);
    REQUIRE(gcode.find("foundation_layers=5") != std::string::npos);
    REQUIRE(gcode.find("MIRROR MODE: layers 6..") != std::string::npos);
}

TEST_CASE("Mirror Mode uses three foundation layers on a flat bed with no offsets", "[QuadroMirror]")
{
    const QuadroMachineProfile profile = sloped_mirror_profile();
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode";
    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_mirror_generate_gcode(path, profile, gcode, error, &plan));
    REQUIRE(plan.foundation_layers == k_quadro_farm_foundation_min);
    REQUIRE(std::abs(plan.head_delta) < 1e-9);
    REQUIRE(gcode.find("MIRROR MODE: layers 4..") != std::string::npos);
    REQUIRE(gcode.find("CURRENT_LAYER=4") != std::string::npos);
}

TEST_CASE("Mirror Mode raises the foundation when the head difference is large", "[QuadroMirror]")
{
    const QuadroMachineProfile profile = sloped_mirror_profile(0, 0.70);
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode";
    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_mirror_generate_gcode(path, profile, gcode, error, &plan));
    REQUIRE(std::abs(plan.head_delta - 0.70) < 1e-9);
    REQUIRE(plan.foundation_layers > k_quadro_farm_foundation_min);
    REQUIRE(plan.foundation_layers <= k_quadro_farm_foundation_max);
    const std::string transition = std::to_string(plan.foundation_layers + 1);
    REQUIRE(gcode.find("MIRROR MODE: layers " + transition + "..") != std::string::npos);
    REQUIRE(gcode.find("CURRENT_LAYER=" + transition) != std::string::npos);
    REQUIRE(gcode.find("CURRENT_LAYER=" + std::to_string(plan.foundation_layers)) == std::string::npos);
}

TEST_CASE("Mirror Mode rejects a head difference that needs more than 8 foundation layers", "[QuadroMirror]")
{
    const QuadroMachineProfile profile = sloped_mirror_profile(0, 2.0);
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode";
    std::string gcode, error;
    REQUIRE_FALSE(quadro_mirror_generate_gcode(path, profile, gcode, error, nullptr));
    REQUIRE(error.find("Head difference") != std::string::npos);
    REQUIRE(error.find("foundation layers can absorb") != std::string::npos);
}

TEST_CASE("Mirror Mode samples T1 on the mirrored X", "[QuadroMirror]")
{
    // On an X slope, mirroring pairs the low left edge of T0 with the high right
    // edge of T1. A shifted, unmirrored T1 would see a smaller difference.
    QuadroMachineProfile profile = sloped_mirror_profile(0.12);
    profile.offsets[1].x = 0.5;
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode";
    std::string gcode, error;
    QuadroFarmPlan plan;
    REQUIRE(quadro_mirror_generate_gcode(path, profile, gcode, error, &plan));
    REQUIRE(plan.slots.size() == 2);
    const QuadroFarmSlot& t0 = plan.slots[0];
    const double shift = plan.slots[1].x0 - t0.x0;
    const double ox1 = profile.offsets[1].x;
    double mirrored = 0, shifted = 0;
    for (int i = 0; i <= 100; ++i) {
        const double x = t0.x0 + (t0.x1 - t0.x0) * i / 100.0;
        const double z0 = profile.mesh.z(x, t0.y0);
        mirrored = std::max(mirrored, std::abs(profile.mesh.z(2.0 * plan.mirror_axis - x + ox1, t0.y0) - z0));
        shifted = std::max(shifted, std::abs(profile.mesh.z(x + shift + ox1, t0.y0) - z0));
    }
    REQUIRE(std::abs(plan.head_delta - mirrored) < 1e-6);
    std::string foundation_error;
    const int shifted_foundation = quadro_farm_foundation_layers(shifted, 0.2, 0.4, 7, foundation_error);
    REQUIRE(foundation_error.empty());
    REQUIRE(plan.foundation_layers > shifted_foundation);
}

TEST_CASE("Mirror Mode preview and generate choose the same foundation", "[QuadroMirror]")
{
    const QuadroMachineProfile profile = sloped_mirror_profile(0.12);
    const std::string path = std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode";
    std::string gcode, error;
    QuadroFarmPlan generated;
    REQUIRE(quadro_mirror_generate_gcode(path, profile, gcode, error, &generated));
    REQUIRE(generated.foundation_layers > k_quadro_farm_foundation_min);
    const QuadroFarmSlot& slot = generated.slots.front();
    const QuadroModelFootprint footprint{slot.x0, slot.y0, slot.x1, slot.y1};
    const QuadroFarmPlan preview = quadro_mirror_preview_plan(profile, footprint, 0.2, 0.2, 0.4, 1.4, "0x0,300x0,300x300,0x300");
    REQUIRE(preview.errors.empty());
    REQUIRE(preview.foundation_layers == generated.foundation_layers);
    REQUIRE(std::abs(preview.head_delta - generated.head_delta) < 1e-6);
}

TEST_CASE("Mirror Mode names itself when the layer height is unsuitable", "[QuadroMirror]")
{
    const QuadroMachineProfile profile = sloped_mirror_profile();
    std::string slice = read_all(std::string(TEST_DATA_DIR) + "/quadro_copy/orca_cube.gcode");
    const std::string key = "; layer_height = 0.2\n";
    const auto at = slice.find(key);
    REQUIRE(at != std::string::npos);
    slice.replace(at, key.size(), "; layer_height = 0.30\n");
    ScopedTemporaryFile file(".gcode");
    std::ofstream(file.string(), std::ios::binary) << slice;
    std::string gcode, error;
    REQUIRE_FALSE(quadro_mirror_generate_gcode(file.string(), profile, gcode, error, nullptr));
    REQUIRE(error.find("not suitable for Mirror Mode") != std::string::npos);
    REQUIRE(error.find("Farm") == std::string::npos);

    const QuadroModelFootprint footprint{100, 100, 140, 140};
    const QuadroFarmPlan preview = quadro_mirror_preview_plan(profile, footprint, 0.2, 0.30, 0.4, 3.0, "0x0,300x0,300x300,0x300");
    REQUIRE(preview.errors.size() == 1);
    REQUIRE(preview.errors.front().code == "PLAN_LAYER_HEIGHT");
    REQUIRE(preview.errors.front().message.find("not suitable for Mirror Mode") != std::string::npos);
    REQUIRE(preview.errors.front().message.find("Farm") == std::string::npos);
}

TEST_CASE("Mirror Mode names itself when a slice command is unsupported", "[QuadroMirror]")
{
    const QuadroMachineProfile profile = mirror_profile();
    REQUIRE(profile.ok);
    std::string slice = read_all(std::string(TEST_DATA_DIR) + "/quadro_farm/cube_input.gcode");
    const auto at = slice.find("end_print");
    REQUIRE(at != std::string::npos);
    slice.insert(at, "SET_DUAL_CARRIAGE CARRIAGE=carriage_t1 MODE=COPY\nUNKNOWN_MACRO\n");
    ScopedTemporaryFile file(".gcode");
    std::ofstream(file.string(), std::ios::binary) << slice;
    std::string gcode, error;
    REQUIRE_FALSE(quadro_mirror_generate_gcode(file.string(), profile, gcode, error, nullptr));
    const std::string expected =
        "unsupported command SET_DUAL_CARRIAGE: carriage modes are owned by Mirror Mode\n"
        "unsupported command UNKNOWN_MACRO: macro or command with unknown semantics; Mirror Mode cannot tell whether it moves the toolhead, extrudes or changes machine state, so it cannot be replicated safely on four heads";
    REQUIRE(error == expected);
    REQUIRE(error.find("Farm") == std::string::npos);
}
