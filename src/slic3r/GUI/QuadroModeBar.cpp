#include "QuadroModeBar.hpp"

#include "DeviceCore/DevManager.h"
#include "DeviceManager.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/SpinInput.hpp"
#include "slic3r/Utils/Http.hpp"

#include <nlohmann/json.hpp>

#include <cctype>
#include <wx/choicdlg.h>
#include <wx/datetime.h>
#include <wx/spinctrl.h>
#include <wx/sizer.h>
#include <wx/stattext.h>

#include <map>

namespace Slic3r { namespace GUI {
namespace {

const QuadroProductionMode k_modes[] = {
    QuadroProductionMode::Normal,
    QuadroProductionMode::Farm,
    QuadroProductionMode::DualColor,
    QuadroProductionMode::Copy,
    QuadroProductionMode::Mirror
};

wxString mode_label(QuadroProductionMode mode)
{
    switch (mode) {
    case QuadroProductionMode::Farm: return _L("Farm");
    case QuadroProductionMode::DualColor: return _L("Dual Color");
    case QuadroProductionMode::Copy: return _L("Copy");
    case QuadroProductionMode::Mirror: return _L("Mirror");
    case QuadroProductionMode::Normal: break;
    }
    return _L("Normal");
}

std::string machine_base_url(const Slic3r::MachineObject* machine)
{
    if (machine == nullptr)
        return {};
    std::string host = machine->get_dev_ip();
    if (host.empty())
        host = machine->get_dev_id();
    if (host.empty())
        return {};
    if (host.rfind("http://", 0) == 0 || host.rfind("https://", 0) == 0)
        return host;
    if (host.find(':') == std::string::npos)
        host += ":7125";
    return "http://" + host;
}

bool http_get(const std::string& url, const std::string& api_key, std::string& body)
{
    bool ok = false;
    auto http = Http::get(url);
    if (!api_key.empty())
        http.header("X-Api-Key", api_key);
    http.timeout_connect(2).timeout_max(8)
        .on_complete([&](std::string response, unsigned status) {
            if (status == 200) {
                body = std::move(response);
                ok = true;
            }
        })
        .on_error([](std::string, std::string, unsigned) {})
        .perform_sync();
    return ok;
}

std::string url_encode(const std::string& text)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char ch : text) {
        if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '/')
            out.push_back((char)ch);
        else {
            out.push_back('%');
            out.push_back(hex[ch >> 4]);
            out.push_back(hex[ch & 0x0f]);
        }
    }
    return out;
}

} // namespace

wxString quadro_farm_error_label(const std::string& code, const std::string& fallback)
{
    if (code == "SLICE_EMPTY")
        return _L("Farm Mode needs one model on the plate.");
    if (code == "SLICE_MULTI_OBJECT")
        return _L("The plate has more than one object. Farm Mode slices exactly one copy of one model.");
    if (code == "SLICE_UNSUPPORTED_TOOL")
        return _L("The model uses more than one colour. Farm Mode needs a single-colour model.");
    if (code == "PLAN_COUNT")
        return _L("Farm Mode needs a multiple of 4 copies.");
    if (code == "PLAN_DOES_NOT_FIT" || code == "PLAN_BED_BOUNDS")
        return _L("That many copies of this model do not fit on the measured bed.");
    if (code == "PLAN_COPY_GAP" || code == "PLAN_COPY_CLEARANCE")
        return _L("The copies or the four heads would be too close to each other.");
    if (code == "PLAN_PURGE_LANES")
        return _L("There is not enough room at the front of the bed for the prime lines.");
    if (code == "PROFILE_MESH_MISSING")
        return _L("The selected printer has no saved bed mesh. Run the bed mesh calibration and save it.");
    if (code == "PROFILE_MESH_AMBIGUOUS")
        return _L("The printer has several saved bed meshes. Choose which one Farm Mode should use.");
    if (code == "PROFILE_OFFSETS_MISSING" || code == "PROFILE_OFFSETS_INVALID" || code == "PROFILE_OFFSETS_IMPLAUSIBLE" || code == "PROFILE_OFFSETS_REFERENCE")
        return _L("The printer has no usable tool offsets (bed_pin_offsets.json). Run the tool offset calibration.");
    if (code == "PROFILE_PRINTER_CFG" || code == "PROFILE_SECTION_MISSING" || code == "PROFILE_INCLUDE_MISSING" || code == "PROFILE_MACRO_MISSING" || code == "PROFILE_FAN_MISSING")
        return _L("The printer config is missing a file Farm Mode needs (printer.cfg, an include, a carriage or a macro).");
    if (code == "PROFILE_OFFLINE")
        return _L("Farm Mode has not downloaded this printer's calibration yet. Connect the printer and select Farm again.");
    if (code == "MODE_NOT_READY")
        return _L("This production mode is not available yet.");
    return from_u8(fallback);
}

QuadroModeBar::QuadroModeBar(wxWindow* parent)
    : wxPanel(parent, wxID_ANY)
{
    SetBackgroundColour(wxGetApp().get_window_default_clr());
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);
    const wxSize button_size = FromDIP(wxSize(108, 28));
    for (int i = 0; i < 5; ++i) {
        auto* button = new Button(this, mode_label(k_modes[i]));
        button->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
        button->SetMinSize(button_size);
        button->Bind(wxEVT_BUTTON, [this, i](wxCommandEvent&) { select(k_modes[i], true); });
        m_buttons[i] = button;
        sizer->Add(button, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(4));
    }
    m_count = new SpinInput(this, _L("Copies"), _L("Copies"), wxDefaultPosition, FromDIP(wxSize(120, 28)), wxTAB_TRAVERSAL, 4, 80, 4, 4);
    m_count->Bind(wxEVT_SPINCTRL, [this](wxCommandEvent&) {
        if (!m_internal && m_on_count)
            m_on_count(m_count->GetValue());
    });
    sizer->Add(m_count, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(4));
    m_status = new wxStaticText(this, wxID_ANY, wxEmptyString);
    sizer->Add(m_status, 1, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(4));
    SetSizer(sizer);
    select(QuadroProductionMode::Normal, false);
}

void QuadroModeBar::select(QuadroProductionMode mode, bool notify)
{
    m_mode = mode;
    for (int i = 0; i < 5; ++i)
        m_buttons[i]->SetStyle(k_modes[i] == mode ? ButtonStyle::Confirm : ButtonStyle::Regular, ButtonType::Compact);
    m_count->Show(mode == QuadroProductionMode::Farm);
    Layout();
    if (GetParent())
        GetParent()->Layout();
    if (notify && m_on_mode)
        m_on_mode(mode);
}

void QuadroModeBar::sync(QuadroProductionMode mode, int count, const wxString& status, bool enabled)
{
    m_internal = true;
    if (mode != m_mode)
        select(mode, false);
    if (count >= 4 && m_count->GetValue() != count)
        m_count->SetValue(count);
    m_count->Enable(enabled && mode == QuadroProductionMode::Farm);
    for (Button* button : m_buttons)
        button->Enable(enabled);
    m_status->SetLabel(status);
    m_internal = false;
    Layout();
    if (GetParent())
        GetParent()->Layout();
}

bool quadro_pull_machine_profile(wxWindow* parent, QuadroMachineProfile& out, wxString& status)
{
    Slic3r::DeviceManager* devices = wxGetApp().getDeviceManager();
    Slic3r::MachineObject* machine = devices ? devices->get_selected_machine() : nullptr;
    const std::string machine_id = machine ? machine->get_dev_id() : std::string();
    auto use_cache = [&](const wxString& reason) {
        QuadroMachineProfile cached;
        if (!machine_id.empty() && quadro_farm_cache_load(machine_id, cached)) {
            out = std::move(cached);
            status = reason + " " + from_u8(out.fetched_at);
            return true;
        }
        status = quadro_farm_error_label("PROFILE_OFFLINE", {});
        out = {};
        out.errors.push_back({"PROFILE_OFFLINE", into_u8(status)});
        return false;
    };
    if (machine == nullptr || machine_base_url(machine).empty())
        return use_cache(_L("Using the last printer calibration from"));

    const std::string base = machine_base_url(machine);
    const std::string api_key = machine->get_access_code();
    std::map<std::string, std::string> files;
    std::string body;
    std::vector<std::string> names;
    if (http_get(base + "/server/files/directory?path=config", api_key, body)) {
        const auto json = nlohmann::json::parse(body, nullptr, false);
        if (json.is_object() && json.contains("result") && json["result"].is_object() && json["result"].contains("files") &&
            json["result"]["files"].is_array()) {
            for (const auto& file : json["result"]["files"]) {
                if (file.contains("filename") && file["filename"].is_string())
                    names.push_back(file["filename"].get<std::string>());
            }
        }
    }
    auto download = [&](const std::string& name) {
        std::string text;
        if (http_get(base + "/server/files/config/" + url_encode(name), api_key, text))
            files[name] = std::move(text);
    };
    if (names.empty()) {
        download("printer.cfg");
        download("bed_pin_offsets.json");
    } else {
        for (const std::string& name : names) {
            const std::string lower = name;
            if (lower == "printer.cfg" || lower == "bed_pin_offsets.json" || lower.size() > 4)
                download(name);
        }
    }
    if (!files.count("printer.cfg"))
        return use_cache(_L("The printer did not answer. Using the last calibration from"));

    QuadroMachineProfile profile = quadro_parse_config_files(files, "");
    if (!profile.ok && profile.mesh_names.size() > 1) {
        wxArrayString choices;
        for (const std::string& name : profile.mesh_names)
            choices.Add(from_u8(name));
        const int index = wxGetSingleChoiceIndex(_L("This printer has more than one saved bed mesh. Choose the mesh Farm Mode should use."),
                                                  _L("Bed mesh"), choices, parent);
        if (index < 0) {
            status = quadro_farm_error_label("PROFILE_MESH_AMBIGUOUS", {});
            out = profile;
            return false;
        }
        profile = quadro_parse_config_files(files, profile.mesh_names[index]);
    }
    profile.machine_id = machine_id;
    profile.fetched_at = into_u8(wxDateTime::Now().FormatISOCombined());
    profile.from_cache = false;
    if (!profile.ok) {
        const std::string code = profile.errors.empty() ? "PROFILE_SECTION_MISSING" : profile.errors.front().code;
        const std::string fallback = profile.errors.empty() ? std::string() : profile.errors.front().message;
        status = quadro_farm_error_label(code, fallback);
        out = std::move(profile);
        return false;
    }
    quadro_farm_cache_store(profile);
    status = _L("Printer calibration downloaded") + " " + from_u8(profile.fetched_at);
    out = std::move(profile);
    return true;
}

}} // namespace Slic3r::GUI
