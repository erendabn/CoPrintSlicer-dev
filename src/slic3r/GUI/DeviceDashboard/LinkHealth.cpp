#include "LinkHealth.hpp"

#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/Utils/NetworkAgentFactory.hpp"

#include <cstdint>
#include <map>
#include <string>

#include <wx/datetime.h>

namespace Slic3r {
namespace GUI {

bool LinkHealth::is_online() const
{
    return m_state == LinkHealthState::Online || m_state == LinkHealthState::KlipperFault;
}

bool LinkHealth::klippy_ready() const
{
    return m_klippy_state == "ready";
}

bool LinkHealth::klippy_faulted() const
{
    return m_klippy_state == "error" || m_klippy_state == "shutdown" || m_klippy_state == "disconnected";
}

bool LinkHealth::ws_down_for_offline(int64_t now_ms) const
{
    if (m_ws_connected)
        return false;
    if (!m_ws_expected)
        return true;
    if (!m_ws_ever_connected)
        return true;
    return m_ws_down_since_ms > 0 && (now_ms - m_ws_down_since_ms) >= kWsReconnectGraceMs;
}

void LinkHealth::begin_attempt(int64_t now_ms)
{
    m_state              = LinkHealthState::Connecting;
    m_http_fail_count    = 0;
    m_had_success        = false;
    m_connect_started_ms = now_ms;
    m_ws_expected        = true;
    m_ws_down_since_ms   = m_ws_connected ? 0 : now_ms;
}

void LinkHealth::recompute(int64_t now_ms)
{
    if (m_state == LinkHealthState::Offline)
        return;

    if (m_http_fail_count >= kHttpFailOfflineCount && ws_down_for_offline(now_ms)) {
        m_state = LinkHealthState::Offline;
        return;
    }

    if (m_state == LinkHealthState::Connecting && !m_had_success && m_connect_started_ms >= 0 &&
        (now_ms - m_connect_started_ms) >= kConnectAttemptMs) {
        m_state = LinkHealthState::Offline;
        return;
    }

    if (klippy_faulted() && m_had_success) {
        m_state = LinkHealthState::KlipperFault;
        return;
    }

    if (m_had_success && klippy_ready()) {
        m_state = LinkHealthState::Online;
        return;
    }

    if (m_had_success && m_ws_connected && m_klippy_state != "startup") {
        m_state = LinkHealthState::Online;
        return;
    }

    if (!m_had_success)
        m_state = LinkHealthState::Connecting;
}

void LinkHealth::connect_started(int64_t now_ms)
{
    begin_attempt(now_ms);
}

void LinkHealth::user_retry(int64_t now_ms)
{
    begin_attempt(now_ms);
    if (m_ws_connected) {
        m_had_success = true;
        m_state       = klippy_faulted() ? LinkHealthState::KlipperFault : LinkHealthState::Online;
    }
}

void LinkHealth::ws_connected(int64_t now_ms)
{
    m_ws_connected      = true;
    m_ws_expected       = true;
    m_ws_ever_connected = true;
    m_ws_down_since_ms  = 0;
    m_had_success       = true;
    if (m_state == LinkHealthState::Offline)
        m_state = LinkHealthState::Connecting;
    recompute(now_ms);
}

void LinkHealth::ws_disconnected(int64_t now_ms)
{
    if (m_ws_connected || m_ws_down_since_ms == 0)
        m_ws_down_since_ms = now_ms;
    m_ws_connected = false;
    recompute(now_ms);
}

void LinkHealth::ws_not_expected(int64_t now_ms)
{
    m_ws_connected     = false;
    m_ws_expected      = false;
    m_ws_down_since_ms = 0;
    recompute(now_ms);
}

void LinkHealth::ws_message(int64_t now_ms)
{
    ws_connected(now_ms);
}

void LinkHealth::http_ok(const std::string &klippy_state, int64_t now_ms)
{
    m_http_fail_count = 0;
    m_had_success     = true;
    m_klippy_state    = klippy_state;
    if (m_state == LinkHealthState::Offline)
        m_state = LinkHealthState::Connecting;
    if (klippy_ready()) {
        m_state = LinkHealthState::Online;
        return;
    }
    if (klippy_faulted()) {
        m_state = LinkHealthState::KlipperFault;
        return;
    }
    m_state = LinkHealthState::Connecting;
    recompute(now_ms);
}

void LinkHealth::http_fail(int64_t now_ms)
{
    ++m_http_fail_count;
    recompute(now_ms);
}

void LinkHealth::klippy_notify(const std::string &klippy_state, int64_t now_ms)
{
    if (klippy_state.empty())
        return;
    m_klippy_state = klippy_state;
    if (klippy_ready() || klippy_faulted())
        m_had_success = true;
    if (m_state == LinkHealthState::Offline && m_ws_connected)
        m_state = LinkHealthState::Connecting;
    recompute(now_ms);
}

void LinkHealth::tick(int64_t now_ms)
{
    recompute(now_ms);
}

void LinkHealth::force_offline(int64_t now_ms)
{
    (void) now_ms;
    m_state           = LinkHealthState::Offline;
    m_had_success     = false;
    m_http_fail_count = 0;
    m_ws_connected    = false;
}

LinkHealthHub &LinkHealthHub::instance()
{
    static LinkHealthHub hub;
    return hub;
}

int64_t LinkHealthHub::now_ms()
{
    return static_cast<int64_t>(wxGetUTCTimeMillis().GetValue());
}

bool LinkHealthHub::uses_link_health(const Slic3r::MachineObject *obj)
{
    if (obj == nullptr)
        return false;
    const std::string &id = obj->printer_agent_id;
    return id == COPRINT_PRINTER_AGENT_ID || id == MOONRAKER_PRINTER_AGENT_ID ||
           id == QIDI_PRINTER_AGENT_ID || id == SNAPMAKER_PRINTER_AGENT_ID ||
           id == CREALITYPRINT_PRINTER_AGENT_ID;
}

LinkHealth &LinkHealthHub::for_dev(const std::string &dev_id)
{
    return m_by_dev[dev_id];
}

const LinkHealth *LinkHealthHub::find(const std::string &dev_id) const
{
    const auto it = m_by_dev.find(dev_id);
    return it == m_by_dev.end() ? nullptr : &it->second;
}

void LinkHealthHub::apply(Slic3r::MachineObject *obj)
{
    if (obj == nullptr || !uses_link_health(obj))
        return;
    const bool want_online = for_dev(obj->get_dev_id()).is_online();
    if (obj->is_online() != want_online)
        obj->set_online_state(want_online);
}

void LinkHealthHub::note_ws_sample(const std::string &dev_id, bool connected, int64_t now_ms)
{
    if (dev_id.empty())
        return;
    const auto it = m_last_ws_sample.find(dev_id);
    const bool known = it != m_last_ws_sample.end();
    const bool was   = known && it->second;
    m_last_ws_sample[dev_id] = connected;
    LinkHealth &health = for_dev(dev_id);
    if (connected && (!known || !was))
        health.ws_connected(now_ms);
    else if (!connected && was)
        health.ws_disconnected(now_ms);
    else
        health.tick(now_ms);
}

} // namespace GUI
} // namespace Slic3r
