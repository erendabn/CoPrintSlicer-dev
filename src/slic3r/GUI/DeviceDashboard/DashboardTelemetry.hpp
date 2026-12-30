#pragma once

#include <array>
#include <string>

#include <nlohmann/json.hpp>

namespace Slic3r {

class MachineObject;

namespace GUI {
namespace DeviceDashboard {

constexpr int kDashboardTelemetryTools = 4;

struct DashboardNozzleTelemetry {
    bool   available{false};
    double current{0.0};
    double target{0.0};
};

struct DashboardFanTelemetry {
    bool available{false};
    int  percent{0};
};

// Values the dashboard currently reads from Moonraker HTTP objects/query.
// Stage 3 will fill the same struct from the WebSocket/MachineObject path.
struct DashboardTelemetry {
    std::array<DashboardNozzleTelemetry, kDashboardTelemetryTools> nozzles{};
    int tool_count{0};

    bool   bed_available{false};
    double bed_current{0.0};
    double bed_target{0.0};

    int         active_tool{-1};
    std::string homed_axes;
    bool        homed{false};

    bool        got_idle_timeout{false};
    std::string idle_state;
    bool        gcode_busy{false};

    bool        got_print_state{false};
    std::string job_state;
    bool        has_active_job{false};
    std::string file_name;
    int         progress_percent{0};
    int         current_layer{0};
    int         total_layers{0};
    double      print_duration{0.0};
    double      filament_used{0.0};
    double      virtual_progress{0.0};
    double      file_position{-1.0};
    int         remaining_seconds{-1};
    int         elapsed_seconds{-1};

    std::array<DashboardFanTelemetry, kDashboardTelemetryTools> fans{};

    bool got_any{false};
};

int  active_tool_index_from_moonraker_extruder(const std::string &extruder);
bool moonraker_fan_percent_from_json(const nlohmann::json &fan_obj, int &out_percent);
int  moonraker_fan_percent_from_speed(double speed);
bool moonraker_json_number_value(const nlohmann::json &object, std::initializer_list<const char *> keys, double &value);
double moonraker_file_progress_fraction(double virtual_progress,
                                        double file_position,
                                        double gcode_start_byte,
                                        double gcode_end_byte);
int moonraker_compute_remaining_seconds(double print_duration_seconds,
                                        double file_progress,
                                        double filament_used,
                                        double filament_total);
int moonraker_compute_total_estimate_seconds(double print_duration_seconds, int remaining_seconds);
int moonraker_slicer_remaining_seconds(int slicer_estimated, double print_duration);
std::string clean_moonraker_print_filename_utf8(std::string name);

const nlohmann::json &moonraker_objects_status(const nlohmann::json &objects_json);

// HTTP path: Moonraker objects JSON (status object, or a query/notify wrapper).
// fan_status is the optional /printer/objects/query fan payload; when null, fans
// are read from objects_json.
DashboardTelemetry dashboard_telemetry_from_moonraker_objects(const nlohmann::json &objects_json,
                                                              const nlohmann::json *fan_status = nullptr);

// WS path: values already parsed onto MachineObject. Unused by the dashboard in this stage.
DashboardTelemetry dashboard_telemetry_from_machine(const MachineObject *machine);

} // namespace DeviceDashboard
} // namespace GUI
} // namespace Slic3r
