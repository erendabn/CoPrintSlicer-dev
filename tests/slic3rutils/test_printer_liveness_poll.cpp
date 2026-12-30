#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/DeviceDashboard/LinkHealth.hpp"
#include "slic3r/GUI/DeviceDashboard/PrinterLivenessPollPolicy.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

using Slic3r::GUI::LinkHealth;
using Slic3r::GUI::LinkHealthState;
using Slic3r::GUI::DeviceDashboard::LivenessProbeTarget;
using Slic3r::GUI::DeviceDashboard::kPrinterLivenessIntervalMs;
using Slic3r::GUI::DeviceDashboard::kPrinterLivenessMaxConcurrent;
using Slic3r::GUI::DeviceDashboard::printer_liveness_due_requests;
using Slic3r::GUI::DeviceDashboard::printer_liveness_phase_ms;

namespace {

LivenessProbeTarget unselected(const char *dev_id, int64_t next_due_ms)
{
    LivenessProbeTarget target;
    target.dev_id      = dev_id;
    target.selected    = false;
    target.in_flight   = false;
    target.next_due_ms = next_due_ms;
    return target;
}

} // namespace

TEST_CASE("Three unselected printers each get one probe per 30s with spread phases",
          "[LinkHealth]")
{
    const int64_t interval = kPrinterLivenessIntervalMs;
    std::vector<LivenessProbeTarget> printers = {
        unselected("A", printer_liveness_phase_ms(0, 3, interval)),
        unselected("B", printer_liveness_phase_ms(1, 3, interval)),
        unselected("C", printer_liveness_phase_ms(2, 3, interval)),
    };

    CHECK(printers[0].next_due_ms == 0);
    CHECK(printers[1].next_due_ms == 10000);
    CHECK(printers[2].next_due_ms == 20000);
    CHECK(printers[0].next_due_ms != printers[1].next_due_ms);
    CHECK(printers[1].next_due_ms != printers[2].next_due_ms);

    std::map<std::string, int> starts;
    int max_concurrent = 0;
    int in_flight      = 0;

    for (int64_t now = 0; now < interval; now += 1000) {
        const auto due = printer_liveness_due_requests(now, true, in_flight, printers);
        CHECK(static_cast<int>(due.size()) + in_flight <= kPrinterLivenessMaxConcurrent);
        for (const auto &id : due) {
            ++starts[id];
            ++in_flight;
            for (auto &printer : printers) {
                if (printer.dev_id == id) {
                    printer.in_flight   = true;
                    printer.next_due_ms = now + interval;
                }
            }
        }
        if (in_flight > max_concurrent)
            max_concurrent = in_flight;
        for (auto &printer : printers) {
            if (printer.in_flight) {
                printer.in_flight = false;
                --in_flight;
            }
        }
    }

    CHECK(starts["A"] == 1);
    CHECK(starts["B"] == 1);
    CHECK(starts["C"] == 1);
    CHECK(max_concurrent <= kPrinterLivenessMaxConcurrent);
}

TEST_CASE("Liveness probes never exceed two concurrent requests", "[LinkHealth]")
{
    std::vector<LivenessProbeTarget> printers = {
        unselected("A", 0),
        unselected("B", 0),
        unselected("C", 0),
    };

    const auto due = printer_liveness_due_requests(0, true, 0, printers);
    CHECK(due.size() == 2);

    const auto blocked = printer_liveness_due_requests(0, true, 2, printers);
    CHECK(blocked.empty());
}

TEST_CASE("Unselected printer poll uses existing LinkHealth HTTP thresholds", "[LinkHealth]")
{
    LinkHealth health;
    health.connect_started(0);
    health.http_ok("ready", 0);
    health.ws_connected(0);
    REQUIRE(health.state() == LinkHealthState::Online);

    health.ws_not_expected(1000);
    CHECK(health.state() == LinkHealthState::Online);
    CHECK(health.is_online());
    CHECK_FALSE(health.ws_connected());

    health.http_ok("ready", 2000);
    CHECK(health.state() == LinkHealthState::Online);

    health.http_fail(32000);
    health.http_fail(62000);
    CHECK(health.state() == LinkHealthState::Online);

    health.http_fail(92000);
    CHECK(health.state() == LinkHealthState::Offline);
    CHECK_FALSE(health.is_online());
    CHECK(health.http_fail_count() == LinkHealth::kHttpFailOfflineCount);
}

TEST_CASE("Selection A to B leaves A online in poll mode and removes B from polling",
          "[LinkHealth]")
{
    LinkHealth printer_a;
    printer_a.connect_started(0);
    printer_a.http_ok("ready", 0);
    printer_a.ws_connected(0);
    REQUIRE(printer_a.state() == LinkHealthState::Online);

    LinkHealth printer_b;
    printer_b.connect_started(0);
    printer_b.http_ok("ready", 0);
    printer_b.ws_not_expected(0);
    REQUIRE(printer_b.state() == LinkHealthState::Online);

    printer_a.ws_not_expected(5000);
    printer_b.ws_connected(5000);

    CHECK(printer_a.state() == LinkHealthState::Online);
    CHECK(printer_a.is_online());
    CHECK_FALSE(printer_a.ws_connected());
    CHECK(printer_b.ws_connected());

    std::vector<LivenessProbeTarget> printers = {
        unselected("A", 5000),
        unselected("B", 5000),
    };
    printers[1].selected = true;

    const auto due = printer_liveness_due_requests(5000, true, 0, printers);
    REQUIRE(due.size() == 1);
    CHECK(due[0] == "A");
}

TEST_CASE("Hidden printer surfaces issue no liveness probes", "[LinkHealth]")
{
    std::vector<LivenessProbeTarget> printers = {
        unselected("A", 0),
        unselected("B", 0),
        unselected("C", 0),
    };

    const auto due = printer_liveness_due_requests(0, false, 0, printers);
    CHECK(due.empty());
}
