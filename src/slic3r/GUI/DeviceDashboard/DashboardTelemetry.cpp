#include "DashboardTelemetry.hpp"

#include "slic3r/GUI/DeviceCore/DevBed.h"
#include "slic3r/GUI/DeviceCore/DevExtruderSystem.h"
#include "slic3r/GUI/DeviceCore/DevFan.h"
#include "slic3r/GUI/DeviceManager.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <initializer_list>
#include <string>

namespace Slic3r {
namespace GUI {
namespace DeviceDashboard {

namespace {

std::string to_lower_ascii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

bool json_has_number(const nlohmann::json &object, const char *key)
{
    return object.is_object() && object.contains(key) && object[key].is_number();
}

void fill_print_job_from_objects(DashboardTelemetry &out, const nlohmann::json &status)
{
    double print_duration = 0.0;
    double filament_used = 0.0;
    double filament_total = 0.0;
    double file_position = -1.0;
    double virtual_progress = 0.0;

    if (status.contains("print_stats") && status["print_stats"].is_object()) {
        const auto &print_stats = status["print_stats"];
        std::string print_state;
        if (print_stats.contains("state") && print_stats["state"].is_string())
            print_state = to_lower_ascii(print_stats["state"].get<std::string>());

        out.job_state = print_state;
        out.has_active_job = print_state == "printing" || print_state == "paused" || print_state == "pausing";
        out.got_print_state = !print_state.empty();
        if (out.has_active_job) {
            if (print_stats.contains("filename") && print_stats["filename"].is_string())
                out.file_name = clean_moonraker_print_filename_utf8(print_stats["filename"].get<std::string>());
            if (print_stats.contains("print_duration") && print_stats["print_duration"].is_number())
                print_duration = print_stats["print_duration"].get<double>();
            if (print_stats.contains("filament_used") && print_stats["filament_used"].is_number())
                filament_used = print_stats["filament_used"].get<double>();
            if (print_stats.contains("info") && print_stats["info"].is_object()) {
                const auto &info = print_stats["info"];
                double value = 0.0;
                if (moonraker_json_number_value(info, {"current_layer", "current_layer_num", "layer", "layer_num"}, value))
                    out.current_layer = std::max(0, static_cast<int>(value));
                if (moonraker_json_number_value(info, {"total_layer", "total_layers", "total_layer_num", "layer_count", "layers"}, value))
                    out.total_layers = std::max(0, static_cast<int>(value));
            }
            out.got_any = true;
        }
    }

    out.print_duration = print_duration;
    out.filament_used = filament_used;
    out.file_position = file_position;
    out.virtual_progress = virtual_progress;

    if (!out.has_active_job)
        return;

    if (status.contains("virtual_sdcard") && status["virtual_sdcard"].is_object()) {
        const auto &virtual_sdcard = status["virtual_sdcard"];
        if (virtual_sdcard.contains("progress") && virtual_sdcard["progress"].is_number())
            virtual_progress = std::clamp(virtual_sdcard["progress"].get<double>(), 0.0, 1.0);
        if (virtual_sdcard.contains("file_position") && virtual_sdcard["file_position"].is_number())
            file_position = virtual_sdcard["file_position"].get<double>();
        if (virtual_progress > 0.0)
            out.progress_percent = std::clamp(static_cast<int>(std::round(virtual_progress * 100.0)), 0, 100);
    }

    out.virtual_progress = virtual_progress;
    out.file_position = file_position;

    const double file_progress = moonraker_file_progress_fraction(virtual_progress, file_position, 0.0, 0.0);
    if (file_progress > 0.0)
        out.progress_percent = std::clamp(static_cast<int>(std::round(file_progress * 100.0)), 0, 100);

    out.remaining_seconds = moonraker_compute_remaining_seconds(
        print_duration, file_progress, filament_used, filament_total);
    out.elapsed_seconds = moonraker_compute_total_estimate_seconds(print_duration, out.remaining_seconds);

    if (out.total_layers > 0 && out.current_layer <= 0)
        out.current_layer = std::clamp(
            static_cast<int>(std::ceil(out.total_layers * std::clamp(out.progress_percent, 0, 100) / 100.0)),
            1,
            out.total_layers);
}

void fill_fans_from_status(DashboardTelemetry &out, const nlohmann::json &fan_status)
{
    int standard_fan_percent = 0;
    bool has_standard_fan = false;
    if (fan_status.contains("fan") && fan_status["fan"].is_object())
        has_standard_fan = moonraker_fan_percent_from_json(fan_status["fan"], standard_fan_percent);

    for (int i = 0; i < kDashboardTelemetryTools; ++i) {
        const std::string object_name = "fan_generic fan_t" + std::to_string(i);
        int fan_percent = 0;
        if (fan_status.contains(object_name) && fan_status[object_name].is_object() &&
            moonraker_fan_percent_from_json(fan_status[object_name], fan_percent)) {
            out.fans[i].percent = fan_percent;
            out.fans[i].available = true;
            out.got_any = true;
        } else {
            out.fans[i].available = false;
        }
    }

    if (has_standard_fan) {
        const int tool_index = out.active_tool >= 0 ? out.active_tool : 0;
        if (!out.fans[tool_index].available || out.fans[tool_index].percent == 0) {
            out.fans[tool_index].percent = standard_fan_percent;
            out.fans[tool_index].available = true;
            out.got_any = true;
        }
    }
}

} // namespace

int active_tool_index_from_moonraker_extruder(const std::string &extruder)
{
    const std::string name = to_lower_ascii(extruder);
    if (name.empty())
        return -1;
    if (name == "extruder" || name == "extruder0")
        return 0;

    static const std::string prefix = "extruder";
    if (name.rfind(prefix, 0) != 0 || name.size() <= prefix.size())
        return -1;

    std::string suffix = name.substr(prefix.size());
    if (!suffix.empty() && (suffix.front() == '_' || suffix.front() == '-'))
        suffix.erase(suffix.begin());
    if (suffix.empty())
        return 0;
    if (suffix.find_first_not_of("0123456789") != std::string::npos)
        return -1;

    const int index = std::stoi(suffix);
    return index >= 0 && index < kDashboardTelemetryTools ? index : -1;
}

int moonraker_fan_percent_from_speed(double speed)
{
    const int pwm = speed <= 1.0
        ? static_cast<int>(speed * 255.0 + 0.5)
        : static_cast<int>(speed + 0.5);
    return std::clamp(static_cast<int>(std::round(pwm / 2.55)), 0, 100);
}

bool moonraker_fan_percent_from_json(const nlohmann::json &fan_obj, int &out_percent)
{
    if (!fan_obj.is_object())
        return false;

    if (fan_obj.contains("speed") && fan_obj["speed"].is_number()) {
        out_percent = moonraker_fan_percent_from_speed(fan_obj["speed"].get<double>());
        return true;
    }

    if (fan_obj.contains("power") && fan_obj["power"].is_number()) {
        const int pwm = static_cast<int>(fan_obj["power"].get<double>() * 255.0 + 0.5);
        out_percent = std::clamp(static_cast<int>(std::round(pwm / 2.55)), 0, 100);
        return true;
    }

    return false;
}

bool moonraker_json_number_value(const nlohmann::json &object, std::initializer_list<const char *> keys, double &value)
{
    if (!object.is_object())
        return false;
    for (const char *key : keys) {
        if (object.contains(key) && object[key].is_number()) {
            value = object[key].get<double>();
            return true;
        }
    }
    return false;
}

int moonraker_remaining_from_ratio(double print_duration_seconds, double fraction_done)
{
    if (print_duration_seconds <= 0.0 || fraction_done <= 0.0 || fraction_done >= 1.0)
        return -1;
    return std::max(0, static_cast<int>(std::round(print_duration_seconds / fraction_done - print_duration_seconds)));
}

double moonraker_file_progress_fraction(double virtual_progress,
                                        double file_position,
                                        double gcode_start_byte,
                                        double gcode_end_byte)
{
    if (gcode_end_byte > gcode_start_byte && file_position >= 0.0) {
        if (file_position <= gcode_start_byte)
            return 0.0;
        if (file_position >= gcode_end_byte)
            return 1.0;
        return (file_position - gcode_start_byte) / (gcode_end_byte - gcode_start_byte);
    }
    return std::clamp(virtual_progress, 0.0, 1.0);
}

int moonraker_compute_remaining_seconds(double print_duration_seconds,
                                        double file_progress,
                                        double filament_used,
                                        double filament_total)
{
    const int file_remaining = moonraker_remaining_from_ratio(print_duration_seconds, file_progress);
    const int filament_remaining = (filament_total > 0.0 && filament_used > 0.0 && filament_used < filament_total)
        ? moonraker_remaining_from_ratio(print_duration_seconds, filament_used / filament_total)
        : -1;
    if (file_remaining > 0 && filament_remaining > 0)
        return (file_remaining + filament_remaining) / 2;
    if (file_remaining > 0)
        return file_remaining;
    if (filament_remaining > 0)
        return filament_remaining;
    return -1;
}

int moonraker_compute_total_estimate_seconds(double print_duration_seconds, int remaining_seconds)
{
    if (print_duration_seconds > 0.0 && remaining_seconds > 0)
        return static_cast<int>(std::round(print_duration_seconds)) + remaining_seconds;
    if (print_duration_seconds > 0.0)
        return static_cast<int>(std::round(print_duration_seconds));
    return -1;
}

int moonraker_slicer_remaining_seconds(int slicer_estimated, double print_duration)
{
    if (slicer_estimated <= 0)
        return -1;
    return std::max(0, slicer_estimated - static_cast<int>(std::round(std::max(0.0, print_duration))));
}

std::string clean_moonraker_print_filename_utf8(std::string name)
{
    auto trim = [](std::string &value) {
        const auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
        value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
        value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    };
    trim(name);
    if (name.empty() || name == "N/A")
        return {};

    std::replace(name.begin(), name.end(), '\\', '/');
    if (name.rfind("file://", 0) == 0)
        name.erase(0, 7);

    std::string lower = to_lower_ascii(name);
    const auto gcodes_pos = lower.find("/gcodes/");
    if (gcodes_pos != std::string::npos)
        name = name.substr(gcodes_pos + 8);
    else if (lower.rfind("gcodes/", 0) == 0)
        name = name.substr(7);
    else if (!name.empty() && name.front() == '/') {
        const auto slash = name.find_last_of('/');
        if (slash != std::string::npos)
            name = name.substr(slash + 1);
    }

    while (!name.empty() && name.front() == '/')
        name.erase(name.begin());
    return name;
}

const nlohmann::json &moonraker_objects_status(const nlohmann::json &objects_json)
{
    if (objects_json.is_object() && objects_json.contains("result") && objects_json["result"].is_object() &&
        objects_json["result"].contains("status") && objects_json["result"]["status"].is_object())
        return objects_json["result"]["status"];
    if (objects_json.is_object() && objects_json.contains("status") && objects_json["status"].is_object())
        return objects_json["status"];
    return objects_json;
}

DashboardTelemetry dashboard_telemetry_from_moonraker_objects(const nlohmann::json &objects_json,
                                                              const nlohmann::json *fan_status)
{
    DashboardTelemetry out;
    const nlohmann::json &status = moonraker_objects_status(objects_json);
    if (!status.is_object())
        return out;

    for (int i = 0; i < kDashboardTelemetryTools; ++i) {
        const std::string object_name = i == 0 ? "extruder" : "extruder" + std::to_string(i);
        if (!status.contains(object_name) || !status[object_name].is_object())
            continue;
        const auto &tool = status[object_name];
        const bool has_temperature = json_has_number(tool, "temperature");
        const bool has_target = json_has_number(tool, "target");
        if (!has_temperature && !has_target)
            continue;

        out.tool_count = std::max(out.tool_count, i + 1);
        out.nozzles[i].available = true;
        if (has_temperature) {
            out.nozzles[i].current = tool["temperature"].get<double>();
            out.got_any = true;
        }
        if (has_target) {
            out.nozzles[i].target = tool["target"].get<double>();
            out.got_any = true;
        }
    }

    if (status.contains("toolhead") && status["toolhead"].is_object()) {
        const auto &toolhead = status["toolhead"];
        if (toolhead.contains("extruder") && toolhead["extruder"].is_string()) {
            out.active_tool = active_tool_index_from_moonraker_extruder(toolhead["extruder"].get<std::string>());
            out.got_any = out.got_any || out.active_tool >= 0;
        }
        if (toolhead.contains("homed_axes") && toolhead["homed_axes"].is_string()) {
            out.homed_axes = toolhead["homed_axes"].get<std::string>();
            const std::string homed = to_lower_ascii(out.homed_axes);
            out.homed = homed.find('x') != std::string::npos &&
                        homed.find('y') != std::string::npos &&
                        homed.find('z') != std::string::npos;
        }
    }

    if (status.contains("idle_timeout") && status["idle_timeout"].is_object()) {
        const auto &idle = status["idle_timeout"];
        if (idle.contains("state") && idle["state"].is_string()) {
            out.got_idle_timeout = true;
            out.idle_state = idle["state"].get<std::string>();
            out.gcode_busy = to_lower_ascii(out.idle_state) == "printing";
        }
    }

    if (status.contains("heater_bed") && status["heater_bed"].is_object()) {
        const auto &bed = status["heater_bed"];
        if (json_has_number(bed, "temperature") || json_has_number(bed, "target"))
            out.bed_available = true;
        if (json_has_number(bed, "temperature")) {
            out.bed_current = bed["temperature"].get<double>();
            out.got_any = true;
        }
        if (json_has_number(bed, "target")) {
            out.bed_target = bed["target"].get<double>();
            out.got_any = true;
        }
    }

    fill_print_job_from_objects(out, status);

    const nlohmann::json *fans = fan_status != nullptr ? fan_status : &status;
    if (fans != nullptr && fans->is_object())
        fill_fans_from_status(out, moonraker_objects_status(*fans));

    return out;
}

DashboardTelemetry dashboard_telemetry_from_machine(const MachineObject *machine)
{
    DashboardTelemetry out;
    if (machine == nullptr)
        return out;

    if (auto *extruders = machine->GetExtderSystem()) {
        const int count = std::max(0, extruders->GetTotalExtderCount());
        out.tool_count = std::min(count, kDashboardTelemetryTools);
        for (int i = 0; i < out.tool_count; ++i) {
            out.nozzles[i].available = true;
            out.nozzles[i].current = static_cast<double>(extruders->GetNozzleTempCurrent(i));
            out.nozzles[i].target = static_cast<double>(extruders->GetNozzleTempTarget(i));
            out.got_any = true;

            const float fan_speed = extruders->GetNozzleFanSpeed(i);
            if (fan_speed >= 0.0f) {
                out.fans[i].available = true;
                out.fans[i].percent = moonraker_fan_percent_from_speed(static_cast<double>(fan_speed));
            }
        }
        out.active_tool = extruders->GetCurrentExtderId();
        if (out.active_tool < 0 || out.active_tool >= kDashboardTelemetryTools)
            out.active_tool = -1;
        else
            out.got_any = true;
    }

    if (auto *bed = machine->GetBed()) {
        out.bed_current = static_cast<double>(bed->GetBedTemp());
        out.bed_target = static_cast<double>(bed->GetBedTempTarget());
        if (out.bed_current > 0.0 || out.bed_target > 0.0) {
            out.bed_available = true;
            out.got_any = true;
        }
    }

    out.homed_axes = machine->homed_axes;
    if (!out.homed_axes.empty()) {
        const std::string homed = to_lower_ascii(out.homed_axes);
        out.homed = homed.find('x') != std::string::npos &&
                    homed.find('y') != std::string::npos &&
                    homed.find('z') != std::string::npos;
    } else {
        const int home_flag = machine->m_home_flag;
        out.homed = (home_flag & 0x7) == 0x7;
        if (out.homed)
            out.homed_axes = "xyz";
    }

    if (!machine->idle_state.empty()) {
        out.got_idle_timeout = true;
        out.idle_state = machine->idle_state;
        out.gcode_busy = to_lower_ascii(out.idle_state) == "printing";
    }

    std::string print_state = machine->moonraker_print_state;
    if (print_state.empty()) {
        if (machine->print_status == "RUNNING")
            print_state = "printing";
        else if (machine->print_status == "PAUSE")
            print_state = "paused";
        else if (machine->print_status == "FINISH")
            print_state = "complete";
        else if (machine->print_status == "FAILED")
            print_state = "error";
        else if (!machine->print_status.empty())
            print_state = "standby";
    } else {
        print_state = to_lower_ascii(print_state);
    }

    out.job_state = print_state;
    out.has_active_job = print_state == "printing" || print_state == "paused" || print_state == "pausing";
    out.got_print_state = !print_state.empty();
    out.print_duration = machine->moonraker_print_duration;
    out.filament_used = machine->moonraker_filament_used;
    out.virtual_progress = machine->moonraker_virtual_progress;
    out.file_position = machine->moonraker_file_position;
    out.current_layer = machine->curr_layer;
    out.total_layers = machine->total_layers;
    if (!machine->subtask_name.empty())
        out.file_name = clean_moonraker_print_filename_utf8(machine->subtask_name);
    else if (!machine->m_gcode_file.empty())
        out.file_name = clean_moonraker_print_filename_utf8(machine->m_gcode_file);

    if (out.has_active_job) {
        out.got_any = true;
        if (out.virtual_progress > 0.0)
            out.progress_percent = std::clamp(static_cast<int>(std::round(out.virtual_progress * 100.0)), 0, 100);
        else
            out.progress_percent = std::clamp(machine->mc_print_percent, 0, 100);

        const double file_progress = moonraker_file_progress_fraction(
            out.virtual_progress, out.file_position, 0.0, 0.0);
        if (file_progress > 0.0)
            out.progress_percent = std::clamp(static_cast<int>(std::round(file_progress * 100.0)), 0, 100);

        out.remaining_seconds = moonraker_compute_remaining_seconds(
            out.print_duration, file_progress, out.filament_used, 0.0);
        out.elapsed_seconds = moonraker_compute_total_estimate_seconds(out.print_duration, out.remaining_seconds);

        if (out.total_layers > 0 && out.current_layer <= 0)
            out.current_layer = std::clamp(
                static_cast<int>(std::ceil(out.total_layers * std::clamp(out.progress_percent, 0, 100) / 100.0)),
                1,
                out.total_layers);
    }

    bool any_per_tool_fan = false;
    for (int i = 0; i < kDashboardTelemetryTools; ++i)
        any_per_tool_fan = any_per_tool_fan || out.fans[i].available;

    if (!any_per_tool_fan) {
        if (auto *fan = machine->GetFan()) {
            const int pwm = static_cast<int>(fan->GetFanGear() & 0xFFu);
            if (pwm > 0 || fan->GetCoolingFanSpeed() > 0) {
                const int tool_index = out.active_tool >= 0 ? out.active_tool : 0;
                out.fans[tool_index].available = true;
                out.fans[tool_index].percent = std::clamp(static_cast<int>(std::round(pwm / 2.55)), 0, 100);
                out.got_any = true;
            }
        }
    }

    return out;
}

} // namespace DeviceDashboard
} // namespace GUI
} // namespace Slic3r
