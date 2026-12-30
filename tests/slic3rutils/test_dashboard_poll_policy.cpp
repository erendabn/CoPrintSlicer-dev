#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/DeviceDashboard/DashboardPollPolicy.hpp"
#include "slic3r/GUI/DeviceDashboard/DashboardTelemetry.hpp"
#include "slic3r/GUI/DeviceDashboard/LinkHealth.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/Utils/MoonrakerPrinterAgent.hpp"

#include <string>

using Slic3r::MachineObject;
using Slic3r::MoonrakerPrinterAgent;
using Slic3r::GUI::LinkHealth;
using Slic3r::GUI::LinkHealthState;
using Slic3r::GUI::DeviceDashboard::DashboardFilamentSelectionsClock;
using Slic3r::GUI::DeviceDashboard::DashboardPollClock;
using Slic3r::GUI::DeviceDashboard::DashboardTelemetry;
using Slic3r::GUI::DeviceDashboard::DashboardTelemetrySource;
using Slic3r::GUI::DeviceDashboard::dashboard_filament_http_is_current;
using Slic3r::GUI::DeviceDashboard::dashboard_poll_actions;
using Slic3r::GUI::DeviceDashboard::dashboard_should_fetch_cached_file;
using Slic3r::GUI::DeviceDashboard::dashboard_should_fetch_filament_selections;
using Slic3r::GUI::DeviceDashboard::dashboard_should_fetch_metadata;
using Slic3r::GUI::DeviceDashboard::dashboard_telemetry_from_machine;
using Slic3r::GUI::DeviceDashboard::kDashboardCoprintInfoIntervalMs;
using Slic3r::GUI::DeviceDashboard::kDashboardFilamentSelectionsBackupMs;
using Slic3r::GUI::DeviceDashboard::kDashboardHttpFallbackIntervalMs;
using Slic3r::GUI::DeviceDashboard::kDashboardServerInfoIntervalMs;
using Slic3r::GUI::DeviceDashboard::select_dashboard_telemetry;

namespace {

DashboardTelemetry sample_telemetry(double nozzle, const char *file_name)
{
    DashboardTelemetry telemetry;
    telemetry.got_any                 = true;
    telemetry.nozzles[0].available    = true;
    telemetry.nozzles[0].current      = nozzle;
    telemetry.bed_available           = true;
    telemetry.bed_current             = 60.0;
    telemetry.got_print_state         = true;
    telemetry.has_active_job          = true;
    telemetry.file_name               = file_name;
    telemetry.progress_percent        = 42;
    return telemetry;
}

std::string notify_klippy(const char *method)
{
    return std::string("{\"jsonrpc\":\"2.0\",\"method\":\"") + method + "\"}";
}

} // namespace

TEST_CASE("WS connected timer policy skips the HTTP status tour", "[DashboardTelemetry]")
{
    DashboardPollClock clock;
    clock.ws_connected         = true;
    clock.now_ms               = 1000;
    clock.last_server_info_ms  = 1000;
    clock.last_coprint_info_ms = 1000;
    clock.identity_fetched     = true;

    const auto first = dashboard_poll_actions(clock);
    CHECK(first.refresh_ui_from_local);
    CHECK_FALSE(first.run_http_status_tour);
    CHECK_FALSE(first.run_server_info);

    clock.now_ms = 1000 + kDashboardServerInfoIntervalMs - 1;
    const auto before = dashboard_poll_actions(clock);
    CHECK_FALSE(before.run_http_status_tour);
    CHECK_FALSE(before.run_server_info);

    clock.now_ms = 1000 + kDashboardServerInfoIntervalMs;
    const auto due = dashboard_poll_actions(clock);
    CHECK_FALSE(due.run_http_status_tour);
    CHECK(due.run_server_info);
}

TEST_CASE("WS down starts a 3s HTTP fallback tour and stops when WS returns", "[DashboardTelemetry]")
{
    DashboardPollClock clock;
    clock.ws_connected         = false;
    clock.now_ms               = 5000;
    clock.last_fallback_ms     = 5000;
    clock.last_coprint_info_ms = 5000;
    clock.identity_fetched     = true;

    const auto waiting = dashboard_poll_actions(clock);
    CHECK_FALSE(waiting.run_http_status_tour);

    clock.now_ms = 5000 + kDashboardHttpFallbackIntervalMs;
    const auto due = dashboard_poll_actions(clock);
    CHECK(due.run_http_status_tour);
    CHECK(due.run_server_info);

    clock.ws_connected        = true;
    clock.last_server_info_ms = clock.now_ms;
    const auto restored = dashboard_poll_actions(clock);
    CHECK_FALSE(restored.run_http_status_tour);
    CHECK_FALSE(restored.run_server_info);
}

TEST_CASE("Dashboard source is MachineObject while WS is up and HTTP while WS is down", "[DashboardTelemetry]")
{
    const DashboardTelemetry ws   = sample_telemetry(210.0, "ws.gcode");
    const DashboardTelemetry http = sample_telemetry(180.0, "http.gcode");

    const auto from_ws = select_dashboard_telemetry(true, &ws, &http, nullptr);
    CHECK(from_ws.source == DashboardTelemetrySource::WebSocket);
    CHECK(from_ws.telemetry.nozzles[0].current == 210.0);
    CHECK(from_ws.telemetry.file_name == "ws.gcode");
    CHECK_FALSE(from_ws.used_last_known);

    const auto from_http = select_dashboard_telemetry(false, &ws, &http, nullptr);
    CHECK(from_http.source == DashboardTelemetrySource::HttpFallback);
    CHECK(from_http.telemetry.nozzles[0].current == 180.0);
    CHECK(from_http.telemetry.file_name == "http.gcode");
}

TEST_CASE("Source switch keeps the last known dashboard values", "[DashboardTelemetry]")
{
    const DashboardTelemetry last = sample_telemetry(205.0, "keep.gcode");
    DashboardTelemetry       empty;

    const auto ws_gap = select_dashboard_telemetry(true, &empty, nullptr, &last);
    CHECK(ws_gap.used_last_known);
    CHECK(ws_gap.telemetry.nozzles[0].current == 205.0);
    CHECK(ws_gap.telemetry.file_name == "keep.gcode");
    CHECK(ws_gap.telemetry.progress_percent == 42);

    const auto http_gap = select_dashboard_telemetry(false, nullptr, &empty, &last);
    CHECK(http_gap.used_last_known);
    CHECK(http_gap.telemetry.bed_current == 60.0);
    CHECK(http_gap.telemetry.file_name == "keep.gcode");
}

TEST_CASE("notify_klippy_shutdown is KlipperFault and ready returns Online", "[DashboardTelemetry][LinkHealth]")
{
    LinkHealth health;
    health.connect_started(0);
    health.ws_connected(0);
    health.http_ok("ready", 0);
    REQUIRE(health.state() == LinkHealthState::Online);

    health.klippy_notify("shutdown", 1000);
    CHECK(health.state() == LinkHealthState::KlipperFault);
    CHECK(health.state() != LinkHealthState::Offline);
    CHECK(health.klippy_state() == "shutdown");

    health.klippy_notify("ready", 2000);
    CHECK(health.state() == LinkHealthState::Online);
    CHECK(health.klippy_state() == "ready");
}

TEST_CASE("Metadata is requested only when the active filename changes", "[DashboardTelemetry]")
{
    CHECK_FALSE(dashboard_should_fetch_metadata("part.gcode", "part.gcode"));
    CHECK_FALSE(dashboard_should_fetch_metadata("part.gcode", ""));
    CHECK(dashboard_should_fetch_metadata("", "part.gcode"));
    CHECK(dashboard_should_fetch_metadata("part.gcode", "other.gcode"));
}

TEST_CASE("Klippy ready asks the agent to subscribe again", "[DashboardTelemetry][MoonrakerPrinterAgent]")
{
    MoonrakerPrinterAgent agent("");
    CHECK_FALSE(agent.websocket_resubscribe_pending());

    agent.ingest_websocket_message("printer", notify_klippy("notify_klippy_shutdown"));
    CHECK_FALSE(agent.websocket_resubscribe_pending());

    agent.ingest_websocket_message("printer", notify_klippy("notify_klippy_ready"));
    CHECK(agent.websocket_resubscribe_pending());
    CHECK(agent.take_websocket_resubscribe_request());
    CHECK_FALSE(agent.websocket_resubscribe_pending());
}

TEST_CASE("MachineObject idle and homed fields feed dashboard telemetry", "[DashboardTelemetry]")
{
    MachineObject machine(nullptr, nullptr, "quadro", "quadro-test", "127.0.0.1");
    machine.idle_state  = "Printing";
    machine.homed_axes  = "xyz";
    machine.klippy_state = "ready";

    const DashboardTelemetry telemetry = dashboard_telemetry_from_machine(&machine);
    CHECK(telemetry.got_idle_timeout);
    CHECK(telemetry.gcode_busy);
    CHECK(telemetry.homed);
    CHECK(telemetry.homed_axes == "xyz");
}

TEST_CASE("Coprint info is due on connect and every 60 seconds", "[DashboardTelemetry]")
{
    DashboardPollClock clock;
    clock.ws_connected     = true;
    clock.now_ms           = 0;
    clock.identity_fetched = false;

    const auto first = dashboard_poll_actions(clock);
    CHECK(first.run_identity_once);
    CHECK(first.run_coprint_info);
    CHECK_FALSE(first.run_http_status_tour);

    clock.identity_fetched     = true;
    clock.last_coprint_info_ms = 1000;
    clock.last_server_info_ms  = 1000;
    clock.now_ms               = 1000 + kDashboardCoprintInfoIntervalMs - 1;
    CHECK_FALSE(dashboard_poll_actions(clock).run_coprint_info);

    clock.now_ms = 1000 + kDashboardCoprintInfoIntervalMs;
    CHECK(dashboard_poll_actions(clock).run_coprint_info);
}

namespace {

int count_filament_fetches(DashboardFilamentSelectionsClock &clock)
{
    if (!dashboard_should_fetch_filament_selections(clock))
        return 0;
    clock.fetched_once   = true;
    clock.event_pending  = false;
    clock.fallback_due   = false;
    clock.last_fetch_ms  = clock.now_ms;
    return 1;
}

} // namespace

TEST_CASE("WS connected filament_selections fetches on connect, notify, and 60s backup",
          "[DashboardTelemetry]")
{
    DashboardFilamentSelectionsClock clock;
    clock.ws_connected = true;
    clock.now_ms       = 1000;

    int requests = count_filament_fetches(clock);
    CHECK(requests == 1);

    clock.now_ms = 1000 + 59000;
    requests += count_filament_fetches(clock);
    CHECK(requests == 1);

    clock.event_pending = true;
    requests += count_filament_fetches(clock);
    CHECK(requests == 2);

    clock.now_ms = 1000 + 59000 + kDashboardFilamentSelectionsBackupMs - 1;
    requests += count_filament_fetches(clock);
    CHECK(requests == 2);

    clock.now_ms = 1000 + 59000 + kDashboardFilamentSelectionsBackupMs;
    requests += count_filament_fetches(clock);
    CHECK(requests == 3);
}

TEST_CASE("Stale filament_selections HTTP reply is ignored after a newer notify",
          "[DashboardTelemetry]")
{
    const unsigned started_generation = 4;
    CHECK(dashboard_filament_http_is_current(started_generation, started_generation));

    const unsigned after_notify = started_generation + 1;
    CHECK_FALSE(dashboard_filament_http_is_current(started_generation, after_notify));
}

TEST_CASE("Metadata and thumbnail are requested once per filename", "[DashboardTelemetry]")
{
    CHECK(dashboard_should_fetch_cached_file("", "job.gcode", false, false));
    CHECK_FALSE(dashboard_should_fetch_cached_file("job.gcode", "job.gcode", false, true));
    CHECK_FALSE(dashboard_should_fetch_cached_file("job.gcode", "job.gcode", true, false));
    CHECK(dashboard_should_fetch_cached_file("job.gcode", "next.gcode", false, true));
    CHECK_FALSE(dashboard_should_fetch_cached_file("job.gcode", "", false, true));

    CHECK(dashboard_should_fetch_metadata("job.gcode", "next.gcode"));
    CHECK_FALSE(dashboard_should_fetch_metadata("job.gcode", "job.gcode"));
}

TEST_CASE("WS down keeps the existing filament_selections backup tour", "[DashboardTelemetry]")
{
    DashboardFilamentSelectionsClock clock;
    clock.ws_connected  = false;
    clock.fetched_once  = true;
    clock.last_fetch_ms = 1000;
    clock.now_ms        = 1000 + 5000;
    clock.fallback_due  = false;
    CHECK_FALSE(dashboard_should_fetch_filament_selections(clock));

    clock.fallback_due = true;
    CHECK(dashboard_should_fetch_filament_selections(clock));

    clock.in_flight = true;
    CHECK_FALSE(dashboard_should_fetch_filament_selections(clock));

    clock.in_flight    = false;
    clock.ws_connected = true;
    clock.fallback_due = true;
    clock.now_ms       = 1000 + 5000;
    CHECK_FALSE(dashboard_should_fetch_filament_selections(clock));
}
