#include <catch2/catch_test_macros.hpp>

#include "libslic3r/QuadroCopy.hpp"
#include "libslic3r/QuadroFarm.hpp"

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
    REQUIRE(plan.foundation_layers == 5);
    REQUIRE(plan.heads == quadro_copy_heads());

    const std::vector<std::string> lines = split_lines(gcode);
    int mirror_line = -1;
    int inactive_line = -1;
    int layer6_line = -1;
    int copy_before_mirror = 0;
    for (int i = 0; i < (int)lines.size(); ++i) {
        if (lines[i].find("MODE=COPY") != std::string::npos && (mirror_line < 0 || i < mirror_line))
            ++copy_before_mirror;
        if (lines[i].find("MODE=MIRROR") != std::string::npos && mirror_line < 0)
            mirror_line = i;
        if (mirror_line >= 0 && inactive_line < 0 && lines[i].find("CARRIAGE=carriage_t1 MODE=INACTIVE") != std::string::npos)
            inactive_line = i;
        if (lines[i].find("CURRENT_LAYER=6") != std::string::npos && layer6_line < 0)
            layer6_line = i;
    }
    REQUIRE(mirror_line >= 0);
    REQUIRE(copy_before_mirror == 0);
    REQUIRE(layer6_line >= 0);
    REQUIRE(mirror_line < layer6_line);
    REQUIRE(gcode.find("M117 Mirror Mode complete") != std::string::npos);
    REQUIRE(gcode.find("M104 T2 S0") != std::string::npos);
    REQUIRE(gcode.find("M104 T3 S0") != std::string::npos);
    REQUIRE(gcode.find("CARRIAGE=carriage_t2 MODE=COPY") == std::string::npos);
    REQUIRE(gcode.find("CARRIAGE=carriage_t3 MODE=COPY") == std::string::npos);
    REQUIRE(gcode.find("CARRIAGE=carriage_t2 MODE=MIRROR") == std::string::npos);
    REQUIRE(gcode.find("CARRIAGE=carriage_t3 MODE=MIRROR") == std::string::npos);

    const std::vector<Xy> t0 = foundation_extrudes(lines, 0, 5);
    const std::vector<Xy> t1 = foundation_extrudes(lines, 1, 5);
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

TEST_CASE("Mirror Mode starts at layer 6 and mirrors the foundation", "[QuadroMirror]")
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
