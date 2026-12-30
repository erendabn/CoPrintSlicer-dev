#ifdef WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <Windows.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <wx/timer.h>

#include "slic3r/GUI/DeviceCore/DevExtruderSystem.h"
#include "slic3r/GUI/DeviceDashboard/DashboardTelemetry.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/Utils/MoonrakerPrinterAgent.hpp"
#include "test_utils.hpp"

#include <chrono>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

using Catch::Matchers::WithinAbs;
using Slic3r::MachineObject;
using Slic3r::MoonrakerPrinterAgent;
using Slic3r::GUI::DeviceDashboard::DashboardTelemetry;
using Slic3r::GUI::DeviceDashboard::dashboard_telemetry_from_machine;
using Slic3r::GUI::DeviceDashboard::dashboard_telemetry_from_moonraker_objects;
using Slic3r::GUI::DeviceDashboard::moonraker_fan_percent_from_speed;

namespace {

nlohmann::json load_quadro_objects()
{
    const std::string path = std::string(TEST_DATA_DIR) + PATH_SEPARATOR + "quadro_moonraker_objects.json";
    std::ifstream in(path);
    REQUIRE(in.good());
    std::ostringstream body;
    body << in.rdbuf();
    auto parsed = nlohmann::json::parse(body.str(), nullptr, false);
    REQUIRE_FALSE(parsed.is_discarded());
    return parsed;
}

std::string notify_status_update(const nlohmann::json &status)
{
    nlohmann::json message;
    message["jsonrpc"] = "2.0";
    message["method"] = "notify_status_update";
    message["params"] = nlohmann::json::array({status, 1.0});
    return message.dump();
}

std::string notify_klippy(const char *method)
{
    nlohmann::json message;
    message["jsonrpc"] = "2.0";
    message["method"] = method;
    return message.dump();
}

void check_same_telemetry(const DashboardTelemetry &http, const DashboardTelemetry &ws)
{
    for (int i = 0; i < 4; ++i) {
        INFO("nozzle " << i);
        CHECK(http.nozzles[i].available == ws.nozzles[i].available);
        CHECK_THAT(http.nozzles[i].current, WithinAbs(ws.nozzles[i].current, 0.05));
        CHECK_THAT(http.nozzles[i].target, WithinAbs(ws.nozzles[i].target, 0.05));
        INFO("fan " << i);
        CHECK(http.fans[i].available == ws.fans[i].available);
        CHECK(http.fans[i].percent == ws.fans[i].percent);
    }
    CHECK(http.tool_count == ws.tool_count);
    CHECK(http.bed_available == ws.bed_available);
    CHECK_THAT(http.bed_current, WithinAbs(ws.bed_current, 0.05));
    CHECK_THAT(http.bed_target, WithinAbs(ws.bed_target, 0.05));
    CHECK(http.active_tool == ws.active_tool);
    CHECK(http.homed_axes == ws.homed_axes);
    CHECK(http.homed == ws.homed);
    CHECK(http.got_idle_timeout == ws.got_idle_timeout);
    CHECK(http.idle_state == ws.idle_state);
    CHECK(http.gcode_busy == ws.gcode_busy);
    CHECK(http.got_print_state == ws.got_print_state);
    CHECK(http.job_state == ws.job_state);
    CHECK(http.has_active_job == ws.has_active_job);
    CHECK(http.file_name == ws.file_name);
    CHECK(http.progress_percent == ws.progress_percent);
    CHECK(http.current_layer == ws.current_layer);
    CHECK(http.total_layers == ws.total_layers);
    CHECK_THAT(http.print_duration, WithinAbs(ws.print_duration, 0.001));
    CHECK(http.remaining_seconds == ws.remaining_seconds);
    CHECK(http.elapsed_seconds == ws.elapsed_seconds);
}

struct WsPath {
    MoonrakerPrinterAgent agent{""};
    MachineObject machine{nullptr, nullptr, "quadro", "quadro-test", "127.0.0.1"};
    std::string last_payload;

    WsPath()
    {
        agent.set_on_local_message_fn([this](std::string, std::string payload) {
            last_payload = std::move(payload);
        });
    }

    void ingest(const std::string &payload)
    {
        last_payload.clear();
        agent.ingest_websocket_message("quadro-test", payload);
        REQUIRE_FALSE(last_payload.empty());
        REQUIRE(machine.parse_json("lan", last_payload) == 0);
    }
};

} // namespace

TEST_CASE("HTTP dashboard telemetry matches the Quadro Moonraker objects fixture", "[DashboardTelemetry]")
{
    const nlohmann::json objects = load_quadro_objects();
    const DashboardTelemetry tel = dashboard_telemetry_from_moonraker_objects(objects);

    REQUIRE(tel.tool_count == 4);
    CHECK(tel.nozzles[0].available);
    CHECK_THAT(tel.nozzles[0].current, WithinAbs(210.5, 0.001));
    CHECK_THAT(tel.nozzles[0].target, WithinAbs(215.0, 0.001));
    CHECK_THAT(tel.nozzles[1].current, WithinAbs(205.0, 0.001));
    CHECK_THAT(tel.nozzles[2].current, WithinAbs(198.2, 0.001));
    CHECK_THAT(tel.nozzles[3].current, WithinAbs(45.0, 0.001));
    CHECK_THAT(tel.nozzles[3].target, WithinAbs(0.0, 0.001));
    CHECK(tel.bed_available);
    CHECK_THAT(tel.bed_current, WithinAbs(60.1, 0.001));
    CHECK_THAT(tel.bed_target, WithinAbs(60.0, 0.001));
    CHECK(tel.active_tool == 2);
    CHECK(tel.homed);
    CHECK(tel.homed_axes == "xyz");
    CHECK(tel.idle_state == "Printing");
    CHECK(tel.gcode_busy);
    CHECK(tel.job_state == "printing");
    CHECK(tel.has_active_job);
    CHECK(tel.file_name == "quadro_job.gcode");
    CHECK(tel.progress_percent == 42);
    CHECK(tel.current_layer == 12);
    CHECK(tel.total_layers == 80);
    CHECK_THAT(tel.print_duration, WithinAbs(600.0, 0.001));
    CHECK(tel.fans[0].available);
    CHECK(tel.fans[0].percent == moonraker_fan_percent_from_speed(0.0));
    CHECK(tel.fans[1].percent == moonraker_fan_percent_from_speed(0.25));
    CHECK(tel.fans[2].percent == moonraker_fan_percent_from_speed(0.5));
    CHECK(tel.fans[3].percent == moonraker_fan_percent_from_speed(1.0));
}

TEST_CASE("WebSocket MachineObject telemetry matches the HTTP dashboard telemetry", "[DashboardTelemetry]")
{
    const nlohmann::json objects = load_quadro_objects();
    const DashboardTelemetry http = dashboard_telemetry_from_moonraker_objects(objects);

    WsPath path;
    path.ingest(notify_status_update(objects));
    const DashboardTelemetry ws = dashboard_telemetry_from_machine(&path.machine);

    REQUIRE(path.machine.GetExtderSystem() != nullptr);
    CHECK(path.machine.GetExtderSystem()->GetTotalExtderCount() == 4);
    CHECK(path.machine.GetExtderSystem()->GetCurrentExtderId() == 2);
    CHECK(path.machine.idle_state == "Printing");
    check_same_telemetry(http, ws);
}

TEST_CASE("A partial extruder2 temperature notify keeps the other WebSocket fields", "[DashboardTelemetry]")
{
    const nlohmann::json objects = load_quadro_objects();
    WsPath path;
    path.ingest(notify_status_update(objects));
    const DashboardTelemetry before = dashboard_telemetry_from_machine(&path.machine);

    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    nlohmann::json partial;
    partial["extruder2"]["temperature"] = 201.7;
    path.ingest(notify_status_update(partial));
    const DashboardTelemetry after = dashboard_telemetry_from_machine(&path.machine);

    CHECK_THAT(after.nozzles[2].current, WithinAbs(201.7, 0.05));
    CHECK_THAT(after.nozzles[0].current, WithinAbs(before.nozzles[0].current, 0.05));
    CHECK_THAT(after.nozzles[1].current, WithinAbs(before.nozzles[1].current, 0.05));
    CHECK_THAT(after.nozzles[3].current, WithinAbs(before.nozzles[3].current, 0.05));
    CHECK_THAT(after.nozzles[2].target, WithinAbs(before.nozzles[2].target, 0.05));
    CHECK_THAT(after.bed_current, WithinAbs(before.bed_current, 0.05));
    CHECK(after.active_tool == before.active_tool);
    CHECK(after.idle_state == before.idle_state);
    CHECK(after.job_state == before.job_state);
    CHECK(after.progress_percent == before.progress_percent);
    CHECK(after.fans[2].percent == before.fans[2].percent);
}

TEST_CASE("Klippy shutdown and ready notifies update MachineObject klippy_state", "[DashboardTelemetry]")
{
    const nlohmann::json objects = load_quadro_objects();
    WsPath path;
    path.ingest(notify_status_update(objects));

    path.ingest(notify_klippy("notify_klippy_shutdown"));
    CHECK(path.machine.klippy_state == "shutdown");

    path.ingest(notify_klippy("notify_klippy_ready"));
    CHECK(path.machine.klippy_state == "ready");
}
