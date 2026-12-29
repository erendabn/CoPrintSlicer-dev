#include "QuadroCopy.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <iterator>
#include <string>

namespace Slic3r {

static QuadroEngineCall copy_call(bool mirror = false)
{
    QuadroEngineCall call;
    call.heads = quadro_copy_heads();
    call.count = k_quadro_copy_count;
    call.foundation_layers = 0;
    call.standby_temp = 140;
    call.timed_preheat = true;
    call.omit_pa_when_unset = false;
    call.mirror = mirror;
    call.title = quadro_mode_title(mirror ? QuadroProductionMode::Mirror : QuadroProductionMode::Copy);
    return call;
}

bool quadro_copy_generate_gcode(const std::string& slice_path, const QuadroMachineProfile& profile,
                                std::string& gcode, std::string& error, QuadroFarmPlan* plan_out)
{
    return quadro_engine_generate_gcode(slice_path, profile, copy_call(), gcode, error, plan_out);
}

QuadroFarmPlan quadro_copy_preview_plan(const QuadroMachineProfile& profile, const QuadroModelFootprint& footprint,
                                        double first_layer_z, double layer_height, double nozzle, double model_height,
                                        const std::string& printable_area)
{
    return quadro_engine_preview_plan(profile, footprint, copy_call(), first_layer_z, layer_height, nozzle, model_height, printable_area);
}

static bool rewrite_pair_file(const std::string& path, std::string& error, const QuadroFarmRewriteControl* control, bool mirror)
{
    const char* mode_name = quadro_mode_title(mirror ? QuadroProductionMode::Mirror : QuadroProductionMode::Copy);
    auto check_cancel = [&]() {
        if (control && control->cancel)
            control->cancel();
    };
    auto report = [&](int percent, const std::string& message) {
        if (control && control->status)
            control->status(percent, message);
    };
    try {
        check_cancel();
        report(82, mirror ? "Mirror: planning" : "Copy: planning");
        QuadroFarmJob job = quadro_farm_get_job();
        if (!job.profile.ok) {
            error = std::string(mode_name) + " has no printer calibration.";
            for (const QuadroFarmError& item : job.profile.errors) {
                if (!error.empty())
                    error += "\n";
                error += item.message;
            }
            job.slice_error = error;
            quadro_farm_set_job(job);
            return false;
        }
        if (job.profile.mesh.matrix.empty()) {
            std::string mesh_error;
            if (!job.profile.mesh.build(mesh_error)) {
                error = mesh_error;
                job.slice_error = error;
                quadro_farm_set_job(job);
                return false;
            }
        }
        std::string gcode;
        QuadroFarmPlan plan;
        const bool generated = mirror ? quadro_mirror_generate_gcode(path, job.profile, gcode, error, &plan)
                                      : quadro_copy_generate_gcode(path, job.profile, gcode, error, &plan);
        if (!generated) {
            job.slice_error = error;
            quadro_farm_set_job(job);
            return false;
        }
        check_cancel();
        const std::string partial = path + ".partial";
        {
            boost::nowide::ofstream output(partial, std::ios::binary | std::ios::trunc);
            if (!output) {
                error = std::string(mode_name) + " could not write the G-code.";
                job.slice_error = error;
                quadro_farm_set_job(job);
                return false;
            }
            output.write(gcode.data(), static_cast<std::streamsize>(gcode.size()));
        }
        boost::system::error_code rename_error;
        boost::filesystem::remove(path, rename_error);
        rename_error.clear();
        boost::filesystem::rename(partial, path, rename_error);
        if (rename_error) {
            boost::system::error_code ignored;
            boost::filesystem::remove(partial, ignored);
            error = std::string(mode_name) + " could not replace the G-code file.";
            job.slice_error = error;
            quadro_farm_set_job(job);
            return false;
        }
        job.plan = plan;
        job.slice_error.clear();
        quadro_farm_set_job(job);
        return true;
    } catch (...) {
        boost::system::error_code ignored;
        boost::filesystem::remove(path + ".partial", ignored);
        throw;
    }
}

bool quadro_rewrite_copy_file(const std::string& path, std::string& error, const QuadroFarmRewriteControl* control)
{
    return rewrite_pair_file(path, error, control, false);
}

bool quadro_mirror_generate_gcode(const std::string& slice_path, const QuadroMachineProfile& profile,
                                  std::string& gcode, std::string& error, QuadroFarmPlan* plan_out)
{
    return quadro_engine_generate_gcode(slice_path, profile, copy_call(true), gcode, error, plan_out);
}

QuadroFarmPlan quadro_mirror_preview_plan(const QuadroMachineProfile& profile, const QuadroModelFootprint& footprint,
                                          double first_layer_z, double layer_height, double nozzle, double model_height,
                                          const std::string& printable_area)
{
    return quadro_engine_preview_plan(profile, footprint, copy_call(true), first_layer_z, layer_height, nozzle, model_height, printable_area);
}

bool quadro_rewrite_mirror_file(const std::string& path, std::string& error, const QuadroFarmRewriteControl* control)
{
    return rewrite_pair_file(path, error, control, true);
}

} // namespace Slic3r
