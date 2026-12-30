#pragma once

#include "slic3r/GUI/DeviceDashboard/DashboardTelemetry.hpp"

#include <cstdint>
#include <string>

namespace Slic3r {
namespace GUI {
namespace DeviceDashboard {

constexpr int64_t kDashboardHttpFallbackIntervalMs        = 3000;
constexpr int64_t kDashboardServerInfoIntervalMs          = 30000;
constexpr int64_t kDashboardCoprintInfoIntervalMs         = 60000;
constexpr int64_t kDashboardFilamentSelectionsBackupMs    = 60000;

enum class DashboardTelemetrySource {
    None,
    WebSocket,
    HttpFallback
};

struct DashboardPollClock {
    int64_t now_ms{0};
    int64_t last_fallback_ms{0};
    int64_t last_server_info_ms{0};
    int64_t last_coprint_info_ms{0};
    bool    identity_fetched{false};
    bool    http_in_flight{false};
    bool    ws_connected{false};
};

struct DashboardPollActions {
    bool refresh_ui_from_local{true};
    bool run_http_status_tour{false};
    bool run_server_info{false};
    bool run_coprint_info{false};
    bool run_identity_once{false};
};

struct DashboardFilamentSelectionsClock {
    int64_t now_ms{0};
    int64_t last_fetch_ms{0};
    bool    ws_connected{false};
    bool    fetched_once{false};
    bool    event_pending{false};
    bool    in_flight{false};
    bool    fallback_due{false};
};

struct DashboardTelemetrySelection {
    DashboardTelemetrySource source{DashboardTelemetrySource::None};
    DashboardTelemetry       telemetry;
    bool                     used_last_known{false};
};

DashboardPollActions dashboard_poll_actions(const DashboardPollClock &clock);

// Single source choice: WebSocket while connected, HTTP fallback while not.
// last_known is kept when the chosen source has not produced a sample yet.
DashboardTelemetrySelection select_dashboard_telemetry(bool                      ws_connected,
                                                       const DashboardTelemetry *ws_telemetry,
                                                       const DashboardTelemetry *http_telemetry,
                                                       const DashboardTelemetry *last_known);

bool dashboard_should_fetch_metadata(const std::string &cached_filename, const std::string &active_filename);

bool dashboard_should_fetch_filament_selections(const DashboardFilamentSelectionsClock &clock);

bool dashboard_should_fetch_cached_file(const std::string &cached_filename,
                                        const std::string &active_filename,
                                        bool               in_flight,
                                        bool               have_cached_result);

bool dashboard_filament_http_is_current(unsigned response_generation, unsigned current_generation);

bool dashboard_file_names_match(const std::string &left, const std::string &right);

} // namespace DeviceDashboard
} // namespace GUI
} // namespace Slic3r
