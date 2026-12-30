#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace Slic3r {

class MachineObject;

namespace GUI {

enum class LinkHealthState {
    Connecting,
    Online,
    KlipperFault,
    Offline
};

// Per-printer reachability decision. Callers feed events; only LinkHealthHub
// writes MachineObject::set_online_state for Moonraker/CoPrint machines.
class LinkHealth
{
public:
    static constexpr int64_t kWsReconnectGraceMs = 10000;
    static constexpr int64_t kConnectAttemptMs   = 20000;
    static constexpr int     kHttpFailOfflineCount = 3;

    void connect_started(int64_t now_ms);
    void user_retry(int64_t now_ms);
    void ws_connected(int64_t now_ms);
    void ws_disconnected(int64_t now_ms);
    void ws_not_expected(int64_t now_ms);
    void ws_message(int64_t now_ms);
    void http_ok(const std::string &klippy_state, int64_t now_ms);
    void http_fail(int64_t now_ms);
    void klippy_notify(const std::string &klippy_state, int64_t now_ms);
    void tick(int64_t now_ms);
    void force_offline(int64_t now_ms);

    LinkHealthState    state() const { return m_state; }
    bool               is_online() const;
    const std::string &klippy_state() const { return m_klippy_state; }
    int                http_fail_count() const { return m_http_fail_count; }
    bool               ws_connected() const { return m_ws_connected; }
    bool               had_success() const { return m_had_success; }

private:
    void recompute(int64_t now_ms);
    void begin_attempt(int64_t now_ms);
    bool klippy_ready() const;
    bool klippy_faulted() const;
    bool ws_down_for_offline(int64_t now_ms) const;

    LinkHealthState m_state{LinkHealthState::Connecting};
    std::string     m_klippy_state;
    int             m_http_fail_count{0};
    bool            m_ws_connected{false};
    bool            m_ws_expected{true};
    bool            m_ws_ever_connected{false};
    bool            m_had_success{false};
    int64_t         m_connect_started_ms{-1};
    int64_t         m_ws_down_since_ms{0};
};

class LinkHealthHub
{
public:
    static LinkHealthHub &instance();
    static int64_t        now_ms();

    static bool uses_link_health(const Slic3r::MachineObject *obj);

    LinkHealth &for_dev(const std::string &dev_id);
    const LinkHealth *find(const std::string &dev_id) const;

    void apply(Slic3r::MachineObject *obj);
    void note_ws_sample(const std::string &dev_id, bool connected, int64_t now_ms);

private:
    std::map<std::string, LinkHealth> m_by_dev;
    std::map<std::string, bool>       m_last_ws_sample;
};

} // namespace GUI
} // namespace Slic3r

