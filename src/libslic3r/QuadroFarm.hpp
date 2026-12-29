// src/slic3r must include this as "../../libslic3r/QuadroFarm.hpp" or via QuadroModeBar.hpp.
// "libslic3r/QuadroFarm.hpp" is found through -isystem, so Xcode -MMD omits it from the .d file.
// A struct change then leaves the old .o linked and the slicer crashes.
#pragma once

#include "Point.hpp"

#include <array>
#include <functional>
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
// Untranslated English name of an engine mode, such as "Copy Mode". Empty for other modes.
const char*          quadro_mode_title(QuadroProductionMode mode);
// Normal, Farm, Copy and Mirror produce G-code. Dual Color stays visible and blocks slicing.
bool                 quadro_mode_ready(QuadroProductionMode mode);

inline bool quadro_mode_uses_engine(const std::string& mode)
{
    return mode == "farm" || mode == "copy" || mode == "mirror";
}

inline bool quadro_mode_is_pair(const std::string& mode)
{
    return mode == "copy" || mode == "mirror";
}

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
    double rotation_distance = 0;
    double max_extrude_only_distance = 50;
    double max_extrude_cross_section = 0.64;
    std::string fan          = "fan_t0";
};

struct QuadroBedMesh
{
    std::string name;
    double min_x = 0, max_x = 0, min_y = 0, max_y = 0;
    int    x_count = 0, y_count = 0;
    int    x_pps = 2, y_pps = 2;
    std::string algo = "lagrange";
    double tension = 0.2;
    int    version = 1;
    // Row-major probe samples, y_count rows of x_count.
    std::vector<double> points;
    // Upsampled surface used by z(). Empty until build() succeeds.
    std::vector<double> matrix;
    int    mx_count = 0, my_count = 0;
    double x_dist = 0, y_dist = 0;

    // Bicubic, Lagrange or direct upsample, then bilinear lookup. Matches Studio BedMesh.
    bool   build(std::string& error);
    double z(double x, double y) const;
    double z_at(double x, double y) const { return z(x, y); }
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
    double fade_start     = 1;
    double fade_end       = 0;
    std::string fingerprint;
    // Raw profile texts, used to rebuild the Studio fingerprint. Not a secret.
    std::map<std::string, std::string> source_files;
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

// Foundation layer count is chosen from the measured head difference.
// Keep the allowed range in this one place.
constexpr int k_quadro_farm_foundation_min = 3;
constexpr int k_quadro_farm_foundation_max = 8;

struct QuadroFarmPlan
{
    int    count      = 0;
    double sync_pitch = 0;
    double min_gap    = 2;
    bool   from_engine = false;
    int    foundation_layers = 0;
    // Largest multiple of 4 whose centered slots stay within the foundation limit.
    int    foundation_fit_count = 0;
    double head_delta = 0;
    double layer_height = 0;
    double nozzle = 0;
    std::string fingerprint;
    std::vector<QuadroFarmSlot>  slots;
    std::vector<QuadroFarmError> errors;
    // Printing heads and the COPY X shift of each head from the T0 command.
    // Copy preview uses these. Farm preview keeps its own four-head offsets.
    std::vector<int> heads;
    std::array<double, 4> copy_delta{};
    // Mirror preview reflects the T1 copy about mirror_axis. Copy and Farm leave these unset.
    bool   mirror = false;
    double mirror_axis = 0;
    bool ok() const { return errors.empty() && count >= 4 && !slots.empty(); }
};

// Plate contents that Farm Mode refuses before a layout is even attempted.
// object_count and instance_count are the printable items on the plate.
// Any positive count is accepted; copies of the same model become separate unit rows.
std::vector<QuadroFarmError> quadro_farm_input_errors(int object_count, int instance_count, bool painted);

class Model;
class DynamicPrintConfig;

struct QuadroFarmUnitRequest
{
    std::vector<size_t> object_indices;
    // Parallel to object_indices. Empty means instance 0 of each listed object.
    std::vector<size_t> instance_indices;
    double              min_gap = 2;
    Vec3d               plate_origin = Vec3d::Zero();
    double              column_x = 0;
    double              head_x_span = 0;
    double              bed_y_span = 0;
    const DynamicPrintConfig* print_config = nullptr;
    // When set, unit length is checked against the planner mesh coverage and one slot per head.
    const QuadroMachineProfile* profile = nullptr;
    double              first_layer_z = 0.2;
    double              layer_height = 0.2;
    double              nozzle = 0.4;
    std::string         printable_area;
};

struct QuadroFarmLayoutScore
{
    int columns = 0;
    int copies  = 0;
    int score   = 0;
};

struct QuadroFarmUnit
{
    int model_count = 0;
    QuadroModelFootprint footprint;
    double height = 0;
    std::vector<QuadroFarmError> errors;
    // Filled only when two or more plate copies were merged. The source Model is not modified.
    // When model_count is 1, slicing keeps using the source Model.
    bool merged = false;
    int columns = 1;
    int copies  = 0;
    // One entry per tried column count, in the order they were scored.
    std::vector<QuadroFarmLayoutScore> layouts;
};

// Builds a temporary one-object Model for Farm slicing. Rotation and scale stay
// as the user left them. Models keep plate order, fill columns front to back,
// and stay at least min_gap apart. The source Model is only read.
bool quadro_farm_build_unit(const Model& source, const QuadroFarmUnitRequest& request, Model& slice_model, QuadroFarmUnit& unit);

// Signature of the inputs that change the merged Farm unit. Same inputs keep
// the same slice Model, so a later Print::apply does not invalidate the slice.
std::string quadro_farm_unit_key(const Model& source, const QuadroFarmUnitRequest& request);

// Rebuilds slice_model only when the input signature differs from cached_key.
// A cache hit leaves slice_model and its ObjectIDs unchanged.
bool quadro_farm_cached_unit(const Model& source, const QuadroFarmUnitRequest& request, Model& slice_model, QuadroFarmUnit& unit, std::string& cached_key);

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
    std::string          slice_error;
    int                  plate_index = -1;
    int                  farm_count  = -1;
};

void          quadro_farm_set_job(const QuadroFarmJob& job);
QuadroFarmJob quadro_farm_get_job();

bool quadro_farm_cache_load(const std::string& machine_id, QuadroMachineProfile& out);
void quadro_farm_cache_store(const QuadroMachineProfile& profile);

// Rewrites a single-tool slice file in place when the print mode is farm.
// Returns false and fills error when Farm Mode cannot produce the file.
struct QuadroFarmRewriteControl
{
    std::function<void(int percent, const std::string& message)> status;
    std::function<void()> cancel;
};

bool quadro_rewrite_farm_file(const std::string& path, const std::string& mode, int requested_count, std::string& error,
                              const QuadroFarmRewriteControl* control = nullptr);

// Safety ceiling for Farm copy search. Fit itself is decided by the plan checks.
inline constexpr int k_quadro_farm_count_cap = 400;

// Area estimate used only to start the copy search. Result is a multiple of 4, at least 4, at most the cap.
int quadro_farm_estimate_copy_count(double bed_width, double bed_height, double unit_width, double unit_height, double min_gap);

// Two decimal places, shared by the sidebar, notifications and Preview.
std::string quadro_farm_format_mm(double mm);

// Studio Farm generator. count 0 searches down from the estimated fit, capped at k_quadro_farm_count_cap.
bool quadro_farm_generate_gcode(const std::string& slice_path, const QuadroMachineProfile& profile, int count,
                                std::string& gcode, std::string& error, QuadroFarmPlan* plan_out);

// Parameterized Studio generator. Farm fills this with today's Farm values.
struct QuadroEngineCall
{
    std::vector<int> heads{0, 1, 2, 3};
    int              count = 0;
    // 0 chooses the foundation from the measured head difference. A positive
    // value keeps that count, for tests and overrides.
    int              foundation_layers = 0;
    double           standby_temp = 140;
    bool             timed_preheat = false;
    bool             omit_pa_when_unset = true;
    bool             mirror = false;
    std::string      title = quadro_mode_title(QuadroProductionMode::Farm);
};

bool quadro_engine_generate_gcode(const std::string& slice_path, const QuadroMachineProfile& profile, const QuadroEngineCall& call,
                                  std::string& gcode, std::string& error, QuadroFarmPlan* plan_out);

QuadroFarmPlan quadro_engine_preview_plan(const QuadroMachineProfile& profile, const QuadroModelFootprint& footprint,
                                          const QuadroEngineCall& call, double first_layer_z, double layer_height, double nozzle,
                                          double model_height, const std::string& printable_area);

// Layout from the model bounds, before a slice exists. Uses the engine auto_layout.
QuadroFarmPlan quadro_farm_preview_plan(const QuadroMachineProfile& profile, const QuadroModelFootprint& footprint,
                                        int requested_count, double first_layer_z, double layer_height, double nozzle,
                                        double model_height, const std::string& printable_area);

// Smallest foundation count that can absorb head_delta. error is set when the
// layer height or the required count is outside the Farm limits.
int quadro_farm_foundation_layers(double head_delta, double layer_height, double nozzle, int layer_count, std::string& error);

// When set, the rewrite keeps the single-tool input next to the farm file.
void quadro_farm_set_keep_input(bool keep);

class PrintConfig;
struct GCodeProcessorResult;

// Preview time and per-head filament come from the Farm file.
// COPY layers write one extrusion stream; each synchronized head uses that length.
bool quadro_farm_apply_gcode_estimate(const std::string& path, const PrintConfig& config,
                                      const QuadroMachineProfile& profile, GCodeProcessorResult& result);

} // namespace Slic3r
