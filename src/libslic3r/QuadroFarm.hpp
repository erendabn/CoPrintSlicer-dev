#pragma once

#include <array>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r {

enum class QuadroProductionMode {
    Normal,
    Farm,
    DualColor,
    Copy,
    Mirror
};

QuadroProductionMode quadro_mode_from_string(const std::string& mode);
const char*          quadro_mode_to_string(QuadroProductionMode mode);
// Normal and Farm produce G-code. The other three are visible and block slicing.
bool                 quadro_mode_ready(QuadroProductionMode mode);

struct QuadroFarmError
{
    std::string code;
    std::string message;
};

struct QuadroToolOffset
{
    double x = 0;
    double y = 0;
    double z = 0;
};

struct QuadroCarriage
{
    double position_min     = 0;
    double position_max     = 0;
    double position_endstop = 0;
};

struct QuadroExtruder
{
    double nozzle_diameter   = 0.4;
    double filament_diameter = 1.75;
    double min_extrude_temp  = 170;
    double max_temp          = 300;
    std::string fan          = "fan_t0";
};

struct QuadroBedMesh
{
    std::string name;
    double min_x = 0, max_x = 0, min_y = 0, max_y = 0;
    int    x_count = 0, y_count = 0;
    // Row-major, y_count rows of x_count samples.
    std::vector<double> points;

    double z_at(double x, double y) const;
    bool   empty() const { return x_count < 2 || y_count < 2 || (int)points.size() < x_count * y_count; }
};

struct QuadroMachineProfile
{
    bool ok = false;
    std::string machine_id;
    std::string fetched_at;
    bool        from_cache = false;
    std::vector<std::string> mesh_names;
    std::string mesh_name;
    QuadroBedMesh mesh;
    std::array<QuadroToolOffset, 4> offsets{};
    std::array<QuadroCarriage, 4>   carriages{};
    QuadroCarriage carriage_y;
    QuadroCarriage carriage_z;
    std::array<QuadroExtruder, 4> extruders{};
    double max_velocity   = 500;
    double max_accel      = 10000;
    double max_z_velocity = 15;
    double min_clearance  = 56.25;
    double bed_max_temp   = 120;
    bool   has_print_home = false;
    bool   has_m109       = false;
    bool   has_m190       = false;
    std::vector<QuadroFarmError> errors;
};

struct QuadroModelFootprint
{
    double min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    double width() const { return max_x - min_x; }
    double height() const { return max_y - min_y; }
    bool   empty() const { return width() <= 0 || height() <= 0; }
};

struct QuadroFarmSlot
{
    int    index = 0;
    int    tool  = 0;
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

struct QuadroFarmPlan
{
    int    count      = 0;
    double sync_pitch = 0;
    double min_gap    = 2;
    std::vector<QuadroFarmSlot>  slots;
    std::vector<QuadroFarmError> errors;
    bool ok() const { return errors.empty() && count >= 4 && !slots.empty(); }
};

// Plate contents that Farm Mode refuses before a layout is even attempted.
// object_count and instance_count are the printable items on the plate.
std::vector<QuadroFarmError> quadro_farm_input_errors(int object_count, int instance_count, bool painted);

// files: relative path -> text. mesh_name empty selects the only saved mesh.
QuadroMachineProfile quadro_parse_config_files(const std::map<std::string, std::string>& files, const std::string& mesh_name);

// requested_count 0 picks the largest multiple of 4 that fits.
QuadroFarmPlan quadro_plan_farm(const QuadroMachineProfile& profile, const QuadroModelFootprint& model, int requested_count);

struct QuadroFarmJob
{
    QuadroProductionMode mode = QuadroProductionMode::Normal;
    QuadroMachineProfile profile;
    QuadroModelFootprint footprint;
    QuadroFarmPlan       plan;
    std::string          block_reason;
    std::string          warning;
};

void          quadro_farm_set_job(const QuadroFarmJob& job);
QuadroFarmJob quadro_farm_get_job();

bool quadro_farm_cache_load(const std::string& machine_id, QuadroMachineProfile& out);
void quadro_farm_cache_store(const QuadroMachineProfile& profile);

// Rewrites a single-tool slice file in place when the print mode is farm.
// Returns false and fills error when Farm Mode cannot produce the file.
bool quadro_rewrite_farm_file(const std::string& path, const std::string& mode, int requested_count, std::string& error);

} // namespace Slic3r
