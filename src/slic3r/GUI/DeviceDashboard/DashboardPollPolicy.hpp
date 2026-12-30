#pragma once

#include "slic3r/GUI/DeviceDashboard/DashboardTelemetry.hpp"

#include <cstdint>
#include <string>

namespace Slic3r {
namespace GUI {
namespace DeviceDashboard {

constexpr int64_t kDashboardHttpFallbackIntervalMs = 3000;
constexpr int64_t kDashboardServerInfoIntervalMs   = 30000;
constexpr int64_t kDashboardCoprintInfoIntervalMs  = 60000;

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

} // namespace DeviceDashboard
} // namespace GUI
} // namespace Slic3r
