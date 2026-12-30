#include "slic3r/GUI/DeviceDashboard/PrinterLivenessPoller.hpp"

#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceDashboard/LinkHealth.hpp"
#include "slic3r/GUI/DeviceDashboard/PrinterLivenessPollPolicy.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/Utils/Http.hpp"

#include <nlohmann/json.hpp>

#include <cctype>
#include <cstdint>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <wx/app.h>
#include <wx/timer.h>

namespace Slic3r {
namespace GUI {

namespace {

std::string to_lower_ascii(std::string value)
{
    for (char &ch : value)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

std::string parse_klippy_state(const std::string &body)
{
    if (body.empty())
        return {};
    auto parsed = nlohmann::json::parse(body, nullptr, false, true);
    if (parsed.is_discarded())
        return {};
    if (parsed.contains("result") && parsed["result"].is_object())
        parsed = parsed["result"];
    if (!parsed.is_object())
        return {};

    bool connected = true;
    if (parsed.contains("klippy_connected") && parsed["klippy_connected"].is_boolean())
        connected = parsed["klippy_connected"].get<bool>();

    std::string state;
    if (parsed.contains("klippy_state") && parsed["klippy_state"].is_string())
        state = to_lower_ascii(parsed["klippy_state"].get<std::string>());

    if (!connected && (state.empty() || state == "ready"))
        return "disconnected";
    return state;
}

std::string moonraker_base_url(const MachineObject *obj)
{
    if (obj == nullptr)
        return {};
    std::string host = obj->get_dev_ip();
    if (host.empty())
        host = obj->get_dev_id();
    if (host.empty())
        return {};
    if (host.rfind("http://", 0) == 0 || host.rfind("https://", 0) == 0)
        return host;
    if (host.find(':') == std::string::npos)
        host += ":7125";
    return "http://" + host;
}

MachineObject *find_machine(DeviceManager *manager, const std::string &dev_id)
{
    if (manager == nullptr || dev_id.empty())
        return nullptr;
    if (MachineObject *obj = manager->get_my_machine(dev_id))
        return obj;
    if (MachineObject *obj = manager->get_local_machine(dev_id))
        return obj;
    return manager->get_user_machine(dev_id);
}

class LivenessTimer : public wxTimer
{
public:
    void Notify() override { PrinterLivenessPoller::instance().tick(); }
};

} // namespace

PrinterLivenessPoller &PrinterLivenessPoller::instance()
{
    static PrinterLivenessPoller poller;
    return poller;
}

void PrinterLivenessPoller::ensure_timer()
{
    if (m_timer != nullptr)
        return;
    m_timer = new LivenessTimer();
    m_timer->Start(1000);
}

void PrinterLivenessPoller::set_surface_visible(const std::string &surface, bool visible)
{
    if (surface.empty())
        return;
    m_surfaces[surface] = visible;
    if (visible)
        ensure_timer();
}

bool PrinterLivenessPoller::surfaces_active() const
{
    bool any_visible = false;
    for (const auto &entry : m_surfaces) {
        if (entry.second) {
            any_visible = true;
            break;
        }
    }
    if (!any_visible)
        return false;
    if (wxTheApp == nullptr)
        return false;
    return wxGetApp().IsActive();
}

void PrinterLivenessPoller::tick()
{
    if (!wxTheApp)
        return;

    DeviceManager *manager = wxGetApp().getDeviceManager();
    if (manager == nullptr)
        return;

    const int64_t now_ms = LinkHealthHub::now_ms();
    MachineObject *selected = manager->get_selected_machine();
    const std::string selected_id = selected != nullptr ? selected->get_dev_id() : std::string();
    std::vector<MachineObject *> machines;
    auto add_machine = [&](MachineObject *obj) {
        if (obj == nullptr || !LinkHealthHub::uses_link_health(obj))
            return;
        const std::string id = obj->get_dev_id();
        if (id.empty())
            return;
        for (MachineObject *kept : machines) {
            if (kept != nullptr && kept->get_dev_id() == id)
                return;
        }
        machines.push_back(obj);
    };

    for (const auto &entry : manager->get_my_machine_list())
        add_machine(entry.second);
    for (const auto &entry : manager->get_local_machinelist())
        add_machine(entry.second);

    std::vector<MachineObject *> unselected;
    for (MachineObject *obj : machines) {
        if (obj->get_dev_id() != selected_id)
            unselected.push_back(obj);
        else
            m_slots.erase(obj->get_dev_id());
    }

    std::vector<DeviceDashboard::LivenessProbeTarget> targets;
    targets.reserve(unselected.size());
    int in_flight_count = 0;
    for (size_t i = 0; i < unselected.size(); ++i) {
        MachineObject *obj = unselected[i];
        ProbeSlot &slot    = m_slots[obj->get_dev_id()];
        if (slot.next_due_ms == 0) {
            slot.next_due_ms = now_ms + DeviceDashboard::printer_liveness_phase_ms(
                                           i, unselected.size(), DeviceDashboard::kPrinterLivenessIntervalMs);
        }
        if (slot.in_flight)
            ++in_flight_count;

        DeviceDashboard::LivenessProbeTarget target;
        target.dev_id      = obj->get_dev_id();
        target.next_due_ms = slot.next_due_ms;
        target.selected    = false;
        target.in_flight   = slot.in_flight;
        targets.push_back(target);
    }

    const auto due = DeviceDashboard::printer_liveness_due_requests(
        now_ms, surfaces_active(), in_flight_count, targets);
    for (const std::string &dev_id : due) {
        MachineObject *obj = find_machine(manager, dev_id);
        if (obj != nullptr)
            start_probe(obj, now_ms);
    }
}

void PrinterLivenessPoller::start_probe(MachineObject *obj, int64_t now_ms)
{
    if (obj == nullptr)
        return;
    const std::string dev_id = obj->get_dev_id();
    const std::string base   = moonraker_base_url(obj);
    if (dev_id.empty())
        return;

    ProbeSlot &slot = m_slots[dev_id];
    if (slot.in_flight)
        return;
    if (base.empty()) {
        slot.next_due_ms = now_ms + DeviceDashboard::kPrinterLivenessIntervalMs;
        return;
    }
    slot.in_flight   = true;
    slot.next_due_ms = now_ms + DeviceDashboard::kPrinterLivenessIntervalMs;

    std::string api_key = obj->get_access_code();
    std::thread([dev_id, base, api_key]() {
        std::string body;
        bool        http_ok = false;
        auto        http    = Http::get(base + "/server/info");
        if (!api_key.empty())
            http.header("X-Api-Key", api_key);
        http.timeout_connect(DeviceDashboard::kPrinterLivenessConnectTimeoutS)
            .timeout_max(DeviceDashboard::kPrinterLivenessTotalTimeoutS)
            .on_complete([&](std::string response, unsigned status) {
                if (status == 200) {
                    body    = std::move(response);
                    http_ok = true;
                }
            })
            .on_error([](std::string, std::string, unsigned) {})
            .perform_sync();

        const bool        reachable = http_ok && !body.empty();
        const std::string klippy    = reachable ? parse_klippy_state(body) : std::string();
        if (!wxTheApp)
            return;
        wxGetApp().CallAfter([dev_id, reachable, klippy]() {
            PrinterLivenessPoller::instance().finish_probe(dev_id, reachable, klippy);
        });
    }).detach();
}

void PrinterLivenessPoller::finish_probe(const std::string &dev_id, bool ok, const std::string &klippy_state)
{
    auto slot_it = m_slots.find(dev_id);
    if (slot_it != m_slots.end())
        slot_it->second.in_flight = false;

    if (!wxTheApp)
        return;
    DeviceManager *manager = wxGetApp().getDeviceManager();
    MachineObject *obj     = find_machine(manager, dev_id);
    if (obj == nullptr || !LinkHealthHub::uses_link_health(obj))
        return;
    if (manager != nullptr) {
        MachineObject *selected = manager->get_selected_machine();
        if (selected != nullptr && selected->get_dev_id() == dev_id)
            return;
    }

    LinkHealthHub &hub    = LinkHealthHub::instance();
    const int64_t  now_ms = LinkHealthHub::now_ms();
    if (ok)
        hub.for_dev(dev_id).http_ok(klippy_state, now_ms);
    else
        hub.for_dev(dev_id).http_fail(now_ms);
    hub.apply(obj);
}

} // namespace GUI
} // namespace Slic3r
