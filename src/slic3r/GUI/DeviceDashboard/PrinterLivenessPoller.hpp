#pragma once

#include <cstdint>
#include <map>
#include <string>

class wxTimer;
class wxTimerEvent;

namespace Slic3r {

class MachineObject;

namespace GUI {

class PrinterLivenessPoller
{
public:
    static PrinterLivenessPoller &instance();

    void set_surface_visible(const std::string &surface, bool visible);
    void tick();

private:
    PrinterLivenessPoller() = default;

    struct ProbeSlot {
        int64_t next_due_ms{0};
        bool    in_flight{false};
    };

    void ensure_timer();
    void start_probe(MachineObject *obj, int64_t now_ms);
    void finish_probe(const std::string &dev_id, bool ok, const std::string &klippy_state);
    bool surfaces_active() const;

    wxTimer *m_timer{nullptr};
    std::map<std::string, bool>      m_surfaces;
    std::map<std::string, ProbeSlot> m_slots;
};

} // namespace GUI
} // namespace Slic3r
