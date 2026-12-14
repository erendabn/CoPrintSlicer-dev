#pragma once

#include "libslic3r/QuadroFarm.hpp"

#include <wx/panel.h>
#include <wx/string.h>

#include <functional>

class Button;
class SpinInput;
class wxStaticText;

namespace Slic3r { namespace GUI {

class QuadroModeBar : public wxPanel
{
public:
    QuadroModeBar(wxWindow* parent);

    void sync(QuadroProductionMode mode, int count, const wxString& status, bool enabled);
    void set_mode_handler(std::function<void(QuadroProductionMode)> handler) { m_on_mode = std::move(handler); }
    void set_count_handler(std::function<void(int)> handler) { m_on_count = std::move(handler); }

private:
    void select(QuadroProductionMode mode, bool notify);

    Button* m_buttons[5]{};
    SpinInput* m_count{nullptr};
    wxStaticText* m_status{nullptr};
    QuadroProductionMode m_mode{QuadroProductionMode::Normal};
    bool m_internal{false};
    std::function<void(QuadroProductionMode)> m_on_mode;
    std::function<void(int)> m_on_count;
};

// Downloads printer.cfg, its includes and bed_pin_offsets.json from the selected Quadro.
// Falls back to the last successful download when the machine is offline.
bool quadro_pull_machine_profile(wxWindow* parent, QuadroMachineProfile& out, wxString& status);

wxString quadro_farm_error_label(const std::string& code, const std::string& fallback);

}} // namespace Slic3r::GUI
