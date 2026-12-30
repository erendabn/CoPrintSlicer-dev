#include "slic3r/GUI/DeviceDashboard/DashboardPollPolicy.hpp"

namespace Slic3r {
namespace GUI {
namespace DeviceDashboard {

namespace {

bool interval_due(int64_t now_ms, int64_t last_ms, int64_t interval_ms)
{
    if (last_ms <= 0)
        return true;
    return now_ms - last_ms >= interval_ms;
}

bool telemetry_usable(const DashboardTelemetry *telemetry)
{
    return telemetry != nullptr && telemetry->got_any;
}

} // namespace

DashboardPollActions dashboard_poll_actions(const DashboardPollClock &clock)
{
    DashboardPollActions actions;
    actions.refresh_ui_from_local = true;
    if (clock.http_in_flight)
        return actions;

    if (!clock.identity_fetched)
        actions.run_identity_once = true;

    if (interval_due(clock.now_ms, clock.last_coprint_info_ms, kDashboardCoprintInfoIntervalMs))
        actions.run_coprint_info = true;

    if (clock.ws_connected) {
        if (interval_due(clock.now_ms, clock.last_server_info_ms, kDashboardServerInfoIntervalMs))
            actions.run_server_info = true;
        return actions;
    }

    if (interval_due(clock.now_ms, clock.last_fallback_ms, kDashboardHttpFallbackIntervalMs)) {
        actions.run_http_status_tour = true;
        actions.run_server_info      = true;
    }
    return actions;
}

DashboardTelemetrySelection select_dashboard_telemetry(bool                      ws_connected,
                                                       const DashboardTelemetry *ws_telemetry,
                                                       const DashboardTelemetry *http_telemetry,
                                                       const DashboardTelemetry *last_known)
{
    DashboardTelemetrySelection selection;
    if (ws_connected && telemetry_usable(ws_telemetry)) {
        selection.source    = DashboardTelemetrySource::WebSocket;
        selection.telemetry = *ws_telemetry;
        return selection;
    }
    if (!ws_connected && telemetry_usable(http_telemetry)) {
        selection.source    = DashboardTelemetrySource::HttpFallback;
        selection.telemetry = *http_telemetry;
        return selection;
    }
    if (telemetry_usable(last_known)) {
        selection.telemetry      = *last_known;
        selection.used_last_known = true;
        if (ws_connected)
            selection.source = DashboardTelemetrySource::WebSocket;
        else
            selection.source = DashboardTelemetrySource::HttpFallback;
        return selection;
    }
    return selection;
}

bool dashboard_should_fetch_metadata(const std::string &cached_filename, const std::string &active_filename)
{
    return !active_filename.empty() && active_filename != cached_filename;
}

} // namespace DeviceDashboard
} // namespace GUI
} // namespace Slic3r
