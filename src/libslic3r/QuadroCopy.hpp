// GUI sources include this as "../../libslic3r/QuadroCopy.hpp".
#pragma once

#include "QuadroFarm.hpp"

#include <string>
#include <vector>

namespace Slic3r {

// Primary and copy heads live here. Parked heads, park targets and clearance
// checks are derived from this pair.
constexpr int k_quadro_copy_primary_head = 0;
constexpr int k_quadro_copy_follow_head  = 1;
constexpr int k_quadro_copy_count        = 2;
constexpr int k_quadro_copy_foundation   = 5;

inline std::vector<int> quadro_copy_heads()
{
    return {k_quadro_copy_primary_head, k_quadro_copy_follow_head};
}

bool quadro_copy_generate_gcode(const std::string& slice_path, const QuadroMachineProfile& profile,
                                std::string& gcode, std::string& error, QuadroFarmPlan* plan_out);

QuadroFarmPlan quadro_copy_preview_plan(const QuadroMachineProfile& profile, const QuadroModelFootprint& footprint,
                                        double first_layer_z, double layer_height, double nozzle, double model_height,
                                        const std::string& printable_area);

bool quadro_rewrite_copy_file(const std::string& path, std::string& error, const QuadroFarmRewriteControl* control = nullptr);

// Mirror uses the Copy engine with the mirror flag set. Copy stays unchanged when the flag is off.
bool quadro_mirror_generate_gcode(const std::string& slice_path, const QuadroMachineProfile& profile,
                                  std::string& gcode, std::string& error, QuadroFarmPlan* plan_out);

QuadroFarmPlan quadro_mirror_preview_plan(const QuadroMachineProfile& profile, const QuadroModelFootprint& footprint,
                                          double first_layer_z, double layer_height, double nozzle, double model_height,
                                          const std::string& printable_area);

bool quadro_rewrite_mirror_file(const std::string& path, std::string& error, const QuadroFarmRewriteControl* control = nullptr);

} // namespace Slic3r
