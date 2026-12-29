#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/DeviceDashboard/LinkHealth.hpp"

#include <cstdint>

using Slic3r::GUI::LinkHealth;
using Slic3r::GUI::LinkHealthState;

namespace {

LinkHealth online_ready(int64_t t0 = 0)
{
    LinkHealth health;
    health.connect_started(t0);
    health.http_ok("ready", t0);
    return health;
}

} // namespace

TEST_CASE("A single HTTP failure leaves Online unchanged", "[LinkHealth]")
{
    LinkHealth health = online_ready();
    REQUIRE(health.state() == LinkHealthState::Online);

    health.http_fail(1000);

    CHECK(health.state() == LinkHealthState::Online);
    CHECK(health.is_online());
    CHECK(health.http_fail_count() == 1);
}

TEST_CASE("Three HTTP failures and a ten second WebSocket gap mark Offline", "[LinkHealth]")
{
    LinkHealth health = online_ready();
    health.ws_connected(0);
    health.ws_disconnected(1000);

    health.http_fail(2000);
    health.http_fail(3000);
    health.http_fail(4000);
    CHECK(health.state() == LinkHealthState::Online);

    health.tick(1000 + LinkHealth::kWsReconnectGraceMs);
    CHECK(health.state() == LinkHealthState::Offline);
    CHECK_FALSE(health.is_online());
}

TEST_CASE("Three HTTP failures mark Offline when WebSocket was never up", "[LinkHealth]")
{
    LinkHealth health = online_ready();
    REQUIRE_FALSE(health.ws_connected());

    health.http_fail(1000);
    health.http_fail(2000);
    CHECK(health.state() == LinkHealthState::Online);

    health.http_fail(3000);
    CHECK(health.state() == LinkHealthState::Offline);
    CHECK_FALSE(health.is_online());
}

TEST_CASE("A ready HTTP success brings Offline back to Online", "[LinkHealth]")
{
    LinkHealth health = online_ready();
    health.http_fail(1000);
    health.http_fail(2000);
    health.http_fail(3000);
    REQUIRE(health.state() == LinkHealthState::Offline);

    health.http_ok("ready", 4000);

    CHECK(health.state() == LinkHealthState::Online);
    CHECK(health.is_online());
}

TEST_CASE("A WebSocket message brings Offline back to Online", "[LinkHealth]")
{
    LinkHealth health = online_ready();
    health.http_fail(1000);
    health.http_fail(2000);
    health.http_fail(3000);
    REQUIRE(health.state() == LinkHealthState::Offline);

    health.ws_message(4000);

    CHECK(health.state() == LinkHealthState::Online);
    CHECK(health.is_online());
}

TEST_CASE("HTTP success with Klipper error is KlipperFault and stays online", "[LinkHealth]")
{
    LinkHealth health = online_ready();

    health.http_ok("error", 1000);

    CHECK(health.state() == LinkHealthState::KlipperFault);
    CHECK(health.is_online());
    CHECK(health.klippy_state() == "error");
}

TEST_CASE("Interleaved WebSocket messages and HTTP failures do not flap Online", "[LinkHealth]")
{
    LinkHealth health = online_ready();
    health.ws_connected(0);

    health.http_fail(1000);
    CHECK(health.state() == LinkHealthState::Online);
    health.ws_message(1500);
    CHECK(health.state() == LinkHealthState::Online);
    health.http_fail(2000);
    CHECK(health.state() == LinkHealthState::Online);
    health.ws_message(2500);
    CHECK(health.state() == LinkHealthState::Online);
    health.http_fail(3000);
    CHECK(health.state() == LinkHealthState::Online);
    CHECK(health.is_online());
}

TEST_CASE("User retry resets counters and returns to Connecting", "[LinkHealth]")
{
    LinkHealth health = online_ready();
    health.http_fail(1000);
    health.http_fail(2000);
    health.http_fail(3000);
    REQUIRE(health.state() == LinkHealthState::Offline);

    health.user_retry(4000);

    CHECK(health.state() == LinkHealthState::Connecting);
    CHECK(health.http_fail_count() == 0);
    CHECK_FALSE(health.had_success());
    CHECK_FALSE(health.is_online());
}

TEST_CASE("A connect attempt with no success becomes Offline after twenty seconds", "[LinkHealth]")
{
    LinkHealth health;
    health.connect_started(0);

    health.tick(LinkHealth::kConnectAttemptMs - 1);
    CHECK(health.state() == LinkHealthState::Connecting);

    health.tick(LinkHealth::kConnectAttemptMs);
    CHECK(health.state() == LinkHealthState::Offline);
    CHECK_FALSE(health.is_online());
}
